/*
 * sxfs3_fixture_test.c -- SxFS v3 format fixtures and the C validator.
 *
 * Builds a set of small v3 images from include/sxfs/sxfs3_format.h: valid
 * ones that use every structure of the format (groups, inode chunks, extent
 * trees with holes, unwritten extents and nodes, inline files, symbolic
 * links, hard links, an indexed directory, extended attributes, the orphan
 * list, a journal to replay and a torn one), and invalid ones, each broken in
 * exactly one way. Every image is then checked by the walker below, and its
 * verdict compared with the one the fixture expects.
 *
 * With --out DIR it also writes each image, the manifest of expected verdicts
 * and the walker's report, so that tests/host/sxfs3_reader.py -- a reader
 * written from docs/fs/SXFS_V3_FORMAT.md without this file -- can check that
 * both agree. That agreement is the gate of V3-A in SXFS_ROADMAP.md.
 *
 * Verdicts:
 *   ok        mountable writable
 *   readonly  valid, with an unknown ro_compat feature
 *   refused   the superblock, the group descriptors, the bitmaps or the
 *             journal superblock are invalid, or a feature is unknown
 *   corrupt   mountable, but a structure below them fails its checks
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

#include "sxfs/sxfs_format.h"
#include "sxfs/sxfs3_format.h"

#define BS SXFS3_BLOCK_SIZE
#define BPG SXFS3_BLOCKS_PER_GROUP

static const int64_t kTime = 1765324800; /* 2025-12-10 00:00:00 UTC */

static void die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "sxfs3-fixture-test: ");
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
    exit(2);
}

static void* xcalloc(size_t count, size_t size) {
    void* memory = calloc(count == 0 ? 1 : count, size == 0 ? 1 : size);
    if (memory == NULL) {
        die("out of memory");
    }
    return memory;
}

/* ===================================================================== */
/* Images                                                                 */
/* ===================================================================== */

struct image {
    uint8_t* data;
    uint64_t blocks;
};

static uint8_t* blk(const struct image* im, uint64_t block) {
    if (block >= im->blocks) {
        die("block %" PRIu64 " outside the image", block);
    }
    return im->data + block * BS;
}

static struct image image_copy(const struct image* im) {
    struct image copy = {xcalloc(im->blocks, BS), im->blocks};
    memcpy(copy.data, im->data, im->blocks * BS);
    return copy;
}

static void image_free(struct image* im) {
    free(im->data);
    im->data = NULL;
}

static struct sxfs3_superblock* sb_of(const struct image* im) {
    return (struct sxfs3_superblock*)im->data;
}

static struct sxfs3_group_desc* gd_of(const struct image* im, uint32_t group) {
    return (struct sxfs3_group_desc*)(blk(im, 1u + group / SXFS3_GROUP_DESCS_PER_BLOCK) +
                                      (group % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
}

static uint8_t* bitmap_of(const struct image* im, uint32_t group) {
    return blk(im, gd_of(im, group)->block_bitmap);
}

static int bit_test(const uint8_t* bitmap, uint32_t bit) {
    return (bitmap[bit / 8u] >> (bit % 8u)) & 1u;
}

static void bit_set(uint8_t* bitmap, uint32_t bit, int value) {
    if (value) {
        bitmap[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
    } else {
        bitmap[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
    }
}

static int is_marked(const struct image* im, uint64_t block) {
    return bit_test(bitmap_of(im, (uint32_t)(block / BPG)), (uint32_t)(block % BPG));
}

static void set_marked(const struct image* im, uint64_t block, int value) {
    bit_set(bitmap_of(im, (uint32_t)(block / BPG)), (uint32_t)(block % BPG), value);
}

static struct sxfs3_inode* ino_rec(const struct image* im, uint64_t ino) {
    return (struct sxfs3_inode*)(blk(im, sxfs3_ino_block(ino)) + sxfs3_ino_offset(ino));
}

static uint32_t seed_of(const struct image* im) {
    return sxfs3_volume_seed(sb_of(im));
}

static void reseal_block(const struct image* im, uint64_t block) {
    struct sxfs3_block_header* header = (struct sxfs3_block_header*)blk(im, block);
    header->checksum = sxfs3_block_checksum(seed_of(im), header);
}

static void reseal_inode(const struct image* im, uint64_t ino) {
    struct sxfs3_inode* inode = ino_rec(im, ino);
    inode->checksum = sxfs3_inode_checksum(seed_of(im), inode);
}

static void reseal_sb(const struct image* im) {
    sb_of(im)->checksum = sxfs3_superblock_checksum(sb_of(im));
}

static void reseal_gd(const struct image* im, uint32_t group) {
    struct sxfs3_group_desc* gd = gd_of(im, group);
    gd->checksum = sxfs3_group_desc_checksum(seed_of(im), group, gd);
}

/* Recomputes everything a descriptor summarises from its bitmap and chunk
 * table, then its checksums. */
static void refresh_gd(const struct image* im, uint32_t group) {
    struct sxfs3_group_desc* gd = gd_of(im, group);
    const uint32_t blocks = sxfs3_group_blocks(sb_of(im)->total_blocks, group);
    const uint8_t* bitmap = bitmap_of(im, group);
    uint32_t free_blocks = 0;
    uint32_t run = 0;
    uint32_t largest = 0;
    for (uint32_t i = 0; i < blocks; ++i) {
        if (bit_test(bitmap, i)) {
            run = 0;
        } else {
            ++free_blocks;
            if (++run > largest) {
                largest = run;
            }
        }
    }
    uint32_t chunks = 0;
    uint32_t free_inodes = 0;
    for (uint64_t table = gd->chunk_table; table != 0;) {
        const struct sxfs3_chunk_table* ct = (const struct sxfs3_chunk_table*)blk(im, table);
        for (uint32_t i = 0; i < ct->count; ++i) {
            ++chunks;
            free_inodes += (uint32_t)__builtin_popcountll(ct->entries[i].free_mask);
        }
        table = ct->next;
    }
    gd->free_blocks = free_blocks;
    gd->largest_free_run = largest;
    gd->chunk_count = chunks;
    gd->free_inodes = free_inodes;
    gd->bitmap_checksum = sxfs3_bitmap_checksum(seed_of(im), bitmap);
    reseal_gd(im, group);
}

static void write_image(const char* path, const struct image* im) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)(im->blocks * BS)) != 0) {
        die("cannot write %s: %s", path, strerror(errno));
    }
    static const uint8_t zero[BS];
    for (uint64_t block = 0; block < im->blocks; ++block) {
        const uint8_t* data = im->data + block * BS;
        if (memcmp(data, zero, BS) != 0 && pwrite(fd, data, BS, (off_t)(block * BS)) != (ssize_t)BS) {
            die("cannot write %s: %s", path, strerror(errno));
        }
    }
    close(fd);
}

/* ===================================================================== */
/* The builder: a minimal formatter for the fixtures                      */
/* ===================================================================== */

struct ext {
    uint64_t logical;
    uint64_t physical;
    uint32_t length;
    uint32_t flags;
};

struct bentry {
    char name[SXFS3_MAX_NAME + 1];
    uint32_t length;
    uint64_t ino;
    uint8_t type;
    uint32_t hash;
};

struct bdir {
    uint64_t ino;
    uint32_t group;
    struct bentry* entries;
    size_t count;
    size_t capacity;
};

struct builder {
    struct image im;
    struct bdir dirs[16];
    size_t dir_count;
    uint64_t meta[1024]; /* blocks with a header, sealed by finish() */
    size_t meta_count;
};

static void add_meta(struct builder* b, uint64_t block) {
    if (b->meta_count == sizeof(b->meta) / sizeof(b->meta[0])) {
        die("too many metadata blocks");
    }
    b->meta[b->meta_count++] = block;
}

static void init_header(struct builder* b, uint64_t block, uint32_t kind, uint64_t owner) {
    struct sxfs3_block_header* header = (struct sxfs3_block_header*)blk(&b->im, block);
    header->magic = kind;
    header->block = block;
    header->sequence = sb_of(&b->im)->sequence;
    header->owner = owner;
    add_meta(b, block);
}

static void builder_init(struct builder* b, uint64_t total_blocks, uint32_t journal_blocks, uint64_t sequence) {
    memset(b, 0, sizeof(*b));
    b->im.blocks = total_blocks;
    b->im.data = xcalloc(total_blocks, BS);
    struct sxfs3_superblock* sb = sb_of(&b->im);
    memcpy(sb->magic, sxfs3_superblock_magic, 8);
    sb->version = SXFS3_VERSION;
    sb->block_size = BS;
    sb->blocks_per_group = BPG;
    sb->total_blocks = total_blocks;
    sb->group_count = sxfs3_group_count_for(total_blocks);
    sb->gdt_blocks = sxfs3_gdt_blocks_for(sb->group_count);
    sb->gdt_block = 1;
    sb->journal_block = 1u + sb->gdt_blocks;
    sb->journal_blocks = journal_blocks;
    sb->flags = SXFS3_FLAG_CLEAN;
    sb->sequence = sequence;
    for (int i = 0; i < 16; ++i) {
        sb->uuid[i] = (uint8_t)(i * 17 + 3);
        sb->hash_seed[i] = (uint8_t)(i * 29 + 11);
    }
    snprintf(sb->label, sizeof(sb->label), "SXFS3-FIXTURE");
    sb->created = sb->last_mount = sb->last_write = (uint64_t)kTime;
    sb->inode_size = SXFS3_INODE_SIZE;
    sb->chunk_inodes = SXFS3_CHUNK_INODES;
    sb->max_name = SXFS3_MAX_NAME;
    sb->error_policy = SXFS3_ERRORS_READ_ONLY;
    sb->backup_superblock[0] = sxfs3_backup_location(total_blocks, 0);
    sb->backup_superblock[1] = sxfs3_backup_location(total_blocks, 1);

    for (uint32_t g = 0; g < sb->group_count; ++g) {
        const uint64_t first = (uint64_t)g * BPG;
        uint64_t bitmap = first;
        if (g == 0) {
            bitmap = sb->journal_block + journal_blocks;
        } else if (g == 1) {
            bitmap = first + 1u + sb->gdt_blocks;
        }
        gd_of(&b->im, g)->block_bitmap = bitmap;
        uint8_t* bits = blk(&b->im, bitmap);
        for (uint32_t i = sxfs3_group_blocks(total_blocks, g); i < BPG; ++i) {
            bit_set(bits, i, 1);
        }
        set_marked(&b->im, bitmap, 1);
    }
    set_marked(&b->im, 0, 1);
    for (uint64_t i = 0; i < sb->gdt_blocks; ++i) {
        set_marked(&b->im, 1u + i, 1);
    }
    for (uint64_t i = 0; i < journal_blocks; ++i) {
        set_marked(&b->im, sb->journal_block + i, 1);
    }
    if (sb->backup_superblock[0] != 0) {
        for (uint64_t i = 0; i <= sb->gdt_blocks; ++i) {
            set_marked(&b->im, sb->backup_superblock[0] + i, 1);
        }
    }
    set_marked(&b->im, sb->backup_superblock[1], 1);

    struct sxfs3_journal_superblock* js = (struct sxfs3_journal_superblock*)blk(&b->im, sb->journal_block);
    init_header(b, sb->journal_block, SXFS3_KIND_JOURNAL_SB, 0);
    js->first_sequence = sequence + 1u;
    js->first_block = 1;
    js->blocks = journal_blocks;
}

static uint64_t alloc_run(struct builder* b, uint32_t group, uint32_t count, uint32_t align) {
    const uint64_t first = (uint64_t)group * BPG;
    const uint32_t blocks = sxfs3_group_blocks(b->im.blocks, group);
    for (uint32_t i = 0; i + count <= blocks; ++i) {
        if ((first + i) % align != 0) {
            continue;
        }
        uint32_t j = 0;
        while (j < count && !is_marked(&b->im, first + i + j)) {
            ++j;
        }
        if (j == count) {
            for (j = 0; j < count; ++j) {
                set_marked(&b->im, first + i + j, 1);
            }
            return first + i;
        }
        i += j;
    }
    die("group %u has no run of %u blocks", group, count);
    return 0;
}

static uint64_t new_inode(struct builder* b, uint32_t group, uint16_t mode) {
    struct sxfs3_group_desc* gd = gd_of(&b->im, group);
    struct sxfs3_chunk_table* table = NULL;
    uint64_t ino = 0;
    if (gd->chunk_table != 0) {
        table = (struct sxfs3_chunk_table*)blk(&b->im, gd->chunk_table);
        for (uint32_t i = 0; i < table->count && ino == 0; ++i) {
            struct sxfs3_chunk_entry* entry = &table->entries[i];
            if (entry->free_mask != 0) {
                const uint32_t slot = (uint32_t)__builtin_ctzll(entry->free_mask);
                entry->free_mask &= ~(1ull << slot);
                ino = sxfs3_ino_of((uint64_t)group * BPG + entry->first_block, slot);
            }
        }
    }
    if (ino == 0) {
        if (table == NULL) {
            const uint64_t block = alloc_run(b, group, 1, 1);
            init_header(b, block, SXFS3_KIND_CHUNK_TABLE, 0);
            gd->chunk_table = block;
            table = (struct sxfs3_chunk_table*)blk(&b->im, block);
        }
        if (table->count == SXFS3_CHUNK_TABLE_ENTRIES) {
            die("the fixtures fit one chunk table per group");
        }
        const uint64_t chunk = alloc_run(b, group, SXFS3_CHUNK_BLOCKS, SXFS3_CHUNK_BLOCKS);
        struct sxfs3_chunk_entry* entry = &table->entries[table->count++];
        entry->first_block = (uint32_t)(chunk - (uint64_t)group * BPG);
        entry->free_mask = ~1ull;
        ino = sxfs3_ino_of(chunk, 0);
    }
    struct sxfs3_inode* inode = ino_rec(&b->im, ino);
    memset(inode, 0, sizeof(*inode));
    inode->ino = ino;
    inode->mode = mode;
    inode->generation = 1;
    inode->link_count = 1;
    inode->mtime = inode->ctime = kTime + (int64_t)(ino % 1000u);
    inode->mtime_ns = inode->ctime_ns = (uint32_t)((ino * 7919u) % 1000000000u);
    inode->btime = kTime;
    struct sxfs3_tree_header* tree = (struct sxfs3_tree_header*)inode->data;
    tree->magic = SXFS3_TREE_MAGIC;
    tree->capacity = SXFS3_ROOT_EXTENTS;
    return ino;
}

static void set_extents(struct builder* b, uint64_t ino, uint32_t group, const struct ext* extents, uint32_t count) {
    struct sxfs3_inode* inode = ino_rec(&b->im, ino);
    struct sxfs3_tree_header* tree = (struct sxfs3_tree_header*)inode->data;
    struct sxfs3_extent* root = (struct sxfs3_extent*)(inode->data + sizeof(*tree));
    uint64_t blocks = 0;
    for (uint32_t i = 0; i < count; ++i) {
        blocks += extents[i].length;
    }
    if (count <= SXFS3_ROOT_EXTENTS) {
        tree->count = (uint16_t)count;
        tree->depth = 0;
        for (uint32_t i = 0; i < count; ++i) {
            root[i] = (struct sxfs3_extent){extents[i].logical, extents[i].physical, extents[i].length, extents[i].flags};
        }
    } else {
        const uint32_t nodes = (count + SXFS3_NODE_EXTENTS - 1u) / SXFS3_NODE_EXTENTS;
        if (nodes > SXFS3_ROOT_EXTENTS) {
            die("the fixtures use at most one level of nodes");
        }
        struct sxfs3_extent_index* index = (struct sxfs3_extent_index*)root;
        for (uint32_t n = 0; n < nodes; ++n) {
            const uint64_t block = alloc_run(b, group, 1, 1);
            init_header(b, block, SXFS3_KIND_EXTENT_NODE, ino);
            struct sxfs3_extent_node* node = (struct sxfs3_extent_node*)blk(&b->im, block);
            const uint32_t first = n * SXFS3_NODE_EXTENTS;
            const uint32_t in_node = count - first < SXFS3_NODE_EXTENTS ? count - first : SXFS3_NODE_EXTENTS;
            node->tree = (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, (uint16_t)in_node, SXFS3_NODE_EXTENTS, 0};
            for (uint32_t i = 0; i < in_node; ++i) {
                const struct ext* e = &extents[first + i];
                node->entries[i] = (struct sxfs3_extent){e->logical, e->physical, e->length, e->flags};
            }
            index[n] = (struct sxfs3_extent_index){extents[first].logical, block, 0};
        }
        tree->count = (uint16_t)nodes;
        tree->depth = 1;
        blocks += nodes;
    }
    inode->allocated_blocks += blocks;
}

static void fill_pattern(uint8_t* data, size_t count, uint32_t seed) {
    for (size_t i = 0; i < count; ++i) {
        data[i] = (uint8_t)(seed * 31u + i * 7u + (i >> 9));
    }
}

static uint64_t write_blocks(struct builder* b, uint32_t group, uint32_t count, uint32_t seed) {
    const uint64_t start = alloc_run(b, group, count, 1);
    fill_pattern(blk(&b->im, start), (size_t)count * BS, seed);
    return start;
}

static struct bdir* find_dir(struct builder* b, uint64_t ino) {
    for (size_t i = 0; i < b->dir_count; ++i) {
        if (b->dirs[i].ino == ino) {
            return &b->dirs[i];
        }
    }
    die("inode %" PRIu64 " is not a directory of the builder", ino);
    return NULL;
}

static void add_entry(struct builder* b, uint64_t dir_ino, const char* name, uint64_t ino) {
    struct bdir* dir = find_dir(b, dir_ino);
    if (dir->count == dir->capacity) {
        dir->capacity = dir->capacity == 0 ? 16 : dir->capacity * 2;
        dir->entries = realloc(dir->entries, dir->capacity * sizeof(*dir->entries));
        if (dir->entries == NULL) {
            die("out of memory");
        }
    }
    struct bentry* entry = &dir->entries[dir->count++];
    memset(entry, 0, sizeof(*entry));
    entry->length = (uint32_t)strlen(name);
    memcpy(entry->name, name, entry->length);
    entry->ino = ino;
    entry->type = sxfs3_dirent_type_of(ino_rec(&b->im, ino)->mode);
}

static uint64_t new_dir(struct builder* b, uint32_t group, uint64_t parent, const char* name) {
    const uint64_t ino = new_inode(b, group, (uint16_t)(SXFS3_MODE_DIRECTORY | 0755u));
    ino_rec(&b->im, ino)->parent = parent == 0 ? ino : parent;
    if (parent == 0) {
        sb_of(&b->im)->root_ino = ino;
    }
    struct bdir* dir = &b->dirs[b->dir_count++];
    memset(dir, 0, sizeof(*dir));
    dir->ino = ino;
    dir->group = group;
    if (parent != 0) {
        add_entry(b, parent, name, ino);
    }
    return ino;
}

static uint64_t new_inline(struct builder* b, uint32_t group, uint16_t mode, const void* content, uint32_t size) {
    const uint64_t ino = new_inode(b, group, mode);
    struct sxfs3_inode* inode = ino_rec(&b->im, ino);
    inode->flags = SXFS3_INODE_INLINE;
    memset(inode->data, 0, sizeof(inode->data));
    memcpy(inode->data, content, size);
    inode->size = size;
    return ino;
}

static uint64_t new_symlink_block(struct builder* b, uint32_t group, const char* target, uint32_t size) {
    const uint64_t ino = new_inode(b, group, (uint16_t)(SXFS3_MODE_SYMLINK | 0777u));
    const uint64_t block = alloc_run(b, group, 1, 1);
    memcpy(blk(&b->im, block), target, size);
    ino_rec(&b->im, ino)->size = size;
    const struct ext extent = {0, block, 1, 0};
    set_extents(b, ino, group, &extent, 1);
    return ino;
}

static void add_xattr(struct builder* b, uint64_t ino, uint32_t group, uint8_t ns, const char* name,
                      const char* value) {
    const uint64_t block = alloc_run(b, group, 1, 1);
    init_header(b, block, SXFS3_KIND_XATTR, ino);
    struct sxfs3_xattr_block* xattr = (struct sxfs3_xattr_block*)blk(&b->im, block);
    const uint32_t name_length = (uint32_t)strlen(name);
    const uint32_t value_length = (uint32_t)strlen(value);
    xattr->area[0] = ns;
    xattr->area[1] = (uint8_t)name_length;
    xattr->area[2] = (uint8_t)value_length;
    xattr->area[3] = (uint8_t)(value_length >> 8);
    memcpy(xattr->area + 4, name, name_length);
    memcpy(xattr->area + 4 + name_length, value, value_length);
    xattr->count = 1;
    xattr->used = (SXFS3_XATTR_ENTRY_HEADER + name_length + value_length + 3u) & ~3u;
    struct sxfs3_inode* inode = ino_rec(&b->im, ino);
    inode->xattr_block = block;
    inode->allocated_blocks += 1;
}

static void write_leaf(struct builder* b, uint64_t block, uint64_t owner, const struct bentry* entries, size_t count) {
    init_header(b, block, SXFS3_KIND_DIR_LEAF, owner);
    uint8_t* data = blk(&b->im, block);
    uint32_t offset = sizeof(struct sxfs3_block_header);
    for (size_t i = 0; i < count; ++i) {
        struct sxfs3_dir_record* record = (struct sxfs3_dir_record*)(data + offset);
        const uint32_t size = i + 1u == count ? BS - offset : sxfs3_dir_record_size(entries[i].length);
        record->ino = entries[i].ino;
        record->record_length = (uint16_t)size;
        record->name_length = (uint8_t)entries[i].length;
        record->type = entries[i].type;
        memcpy(data + offset + SXFS3_DIR_RECORD_HEADER, entries[i].name, entries[i].length);
        offset += size;
    }
    if (count == 0) {
        struct sxfs3_dir_record* record = (struct sxfs3_dir_record*)(data + offset);
        record->record_length = (uint16_t)(BS - offset);
    }
}

static int entry_order(const void* a, const void* b) {
    const struct bentry* x = (const struct bentry*)a;
    const struct bentry* y = (const struct bentry*)b;
    if (x->hash != y->hash) {
        return x->hash < y->hash ? -1 : 1;
    }
    return strcmp(x->name, y->name);
}

static void finish_dirs(struct builder* b) {
    const uint32_t leaf_room = BS - (uint32_t)sizeof(struct sxfs3_block_header);
    for (size_t d = 0; d < b->dir_count; ++d) {
        struct bdir* dir = &b->dirs[d];
        struct sxfs3_inode* inode = ino_rec(&b->im, dir->ino);
        uint32_t total = 0;
        for (size_t i = 0; i < dir->count; ++i) {
            dir->entries[i].hash = sxfs3_name_hash(sb_of(&b->im), dir->entries[i].name, dir->entries[i].length);
            total += sxfs3_dir_record_size(dir->entries[i].length);
        }
        if (dir->count == 0) {
            inode->size = 0;
            continue;
        }
        if (total <= leaf_room) {
            const uint64_t block = alloc_run(b, dir->group, 1, 1);
            write_leaf(b, block, dir->ino, dir->entries, dir->count);
            const struct ext extent = {0, block, 1, 0};
            set_extents(b, dir->ino, dir->group, &extent, 1);
            inode->size = BS;
            continue;
        }
        qsort(dir->entries, dir->count, sizeof(*dir->entries), entry_order);
        size_t starts[SXFS3_DIR_INDEX_ENTRIES];
        size_t leaves = 0;
        uint32_t used = leaf_room;
        for (size_t i = 0; i < dir->count; ++i) {
            const uint32_t size = sxfs3_dir_record_size(dir->entries[i].length);
            if (used + size > leaf_room) {
                if (leaves == SXFS3_DIR_INDEX_ENTRIES) {
                    die("directory too large for one index block");
                }
                starts[leaves++] = i;
                used = 0;
            }
            used += size;
        }
        const uint64_t first = alloc_run(b, dir->group, (uint32_t)(1u + leaves), 1);
        init_header(b, first, SXFS3_KIND_DIR_INDEX, dir->ino);
        struct sxfs3_dir_index* index = (struct sxfs3_dir_index*)blk(&b->im, first);
        index->count = (uint16_t)leaves;
        index->capacity = SXFS3_DIR_INDEX_ENTRIES;
        index->depth = 0;
        for (size_t k = 0; k < leaves; ++k) {
            const size_t end = k + 1u < leaves ? starts[k + 1u] : dir->count;
            write_leaf(b, first + 1u + k, dir->ino, &dir->entries[starts[k]], end - starts[k]);
            uint32_t hash = 0;
            if (k > 0) {
                hash = dir->entries[starts[k]].hash;
                if (hash == dir->entries[starts[k] - 1u].hash) {
                    hash |= SXFS3_HASH_CONTINUES;
                }
            }
            index->entries[k] = (struct sxfs3_dir_index_entry){hash, (uint32_t)(k + 1u)};
        }
        const struct ext extent = {0, first, (uint32_t)(1u + leaves), 0};
        set_extents(b, dir->ino, dir->group, &extent, 1);
        inode->flags |= SXFS3_INODE_INDEXED;
        inode->size = (uint64_t)(1u + leaves) * BS;
    }
}

static void finish(struct builder* b) {
    finish_dirs(b);
    struct sxfs3_superblock* sb = sb_of(&b->im);
    const uint32_t seed = seed_of(&b->im);
    uint64_t used_inodes = 0;
    for (uint32_t g = 0; g < sb->group_count; ++g) {
        for (uint64_t table = gd_of(&b->im, g)->chunk_table; table != 0;) {
            const struct sxfs3_chunk_table* ct = (const struct sxfs3_chunk_table*)blk(&b->im, table);
            for (uint32_t i = 0; i < ct->count; ++i) {
                const uint64_t chunk = (uint64_t)g * BPG + ct->entries[i].first_block;
                for (uint32_t slot = 0; slot < SXFS3_CHUNK_INODES; ++slot) {
                    if ((ct->entries[i].free_mask >> slot) & 1u) {
                        continue;
                    }
                    const uint64_t ino = sxfs3_ino_of(chunk, slot);
                    struct sxfs3_inode* inode = ino_rec(&b->im, ino);
                    inode->checksum = sxfs3_inode_checksum(seed, inode);
                    ++used_inodes;
                }
            }
            table = ct->next;
        }
    }
    for (size_t i = 0; i < b->meta_count; ++i) {
        reseal_block(&b->im, b->meta[i]);
    }
    uint64_t free_blocks = 0;
    for (uint32_t g = 0; g < sb->group_count; ++g) {
        refresh_gd(&b->im, g);
        free_blocks += gd_of(&b->im, g)->free_blocks;
    }
    sb->free_blocks = free_blocks;
    sb->used_inodes = used_inodes;
    reseal_sb(&b->im);
    for (int i = 0; i < 2; ++i) {
        const uint64_t backup = sb->backup_superblock[i];
        if (backup != 0) {
            memcpy(blk(&b->im, backup), sb, sizeof(*sb));
        }
    }
    if (sb->backup_superblock[0] != 0) {
        memcpy(blk(&b->im, sb->backup_superblock[0] + 1u), blk(&b->im, 1), (size_t)sb->gdt_blocks * BS);
    }
    for (size_t d = 0; d < b->dir_count; ++d) {
        free(b->dirs[d].entries);
    }
}

/* ---- The two images the fixtures start from ----------------------------- */

struct refs {
    uint64_t root, hello, big, frag, docs, sub, hard, link, orphan, frag_node, root_leaf, docs_index;
    uint64_t frag_first_data, free_slot_ino;
};

enum { VARIANT_BASE = 0, VARIANT_REPLAYED = 1, VARIANT_UNREACHABLE = 2 };

static struct image build_basic(int variant, struct refs* refs) {
    struct builder b;
    builder_init(&b, SXFS3_MIN_TOTAL_BLOCKS, 256, 1);
    struct refs r;
    memset(&r, 0, sizeof(r));
    r.root = new_dir(&b, 0, 0, NULL);

    static const char hello[] = "Hello from SxFS v3.\n";
    r.hello = new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), hello, (uint32_t)strlen(hello));
    add_entry(&b, r.root, "hello.txt", r.hello);
    add_xattr(&b, r.hello, 0, SXFS3_XATTR_NS_USER, "comment", "inline file with an attribute");

    /* Two written blocks, a hole, three unwritten blocks, one more written
     * block, and a size that ends inside it. */
    r.big = new_inode(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0640u));
    {
        const struct ext extents[3] = {
            {0, write_blocks(&b, 0, 2, 1), 2, 0},
            {10, alloc_run(&b, 0, 3, 1), 3, SXFS3_EXTENT_UNWRITTEN},
            {13, write_blocks(&b, 0, 1, 2), 1, 0},
        };
        fill_pattern(blk(&b.im, extents[1].physical), 3u * BS, 9); /* must read as zero */
        set_extents(&b, r.big, 0, extents, 3);
        ino_rec(&b.im, r.big)->size = 14u * BS - 100u;
        ino_rec(&b.im, r.big)->uid = 1000;
        ino_rec(&b.im, r.big)->gid = 100;
    }
    add_entry(&b, r.root, "big.bin", r.big);

    /* Eight one-block extents with a freed gap after each: a tree with a node. */
    r.frag = new_inode(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0600u));
    {
        struct ext extents[8];
        uint64_t gaps[8];
        for (uint32_t i = 0; i < 8; ++i) {
            extents[i] = (struct ext){i, write_blocks(&b, 0, 1, 20u + i), 1, 0};
            gaps[i] = alloc_run(&b, 0, 1, 1);
        }
        for (uint32_t i = 0; i < 8; ++i) {
            set_marked(&b.im, gaps[i], 0);
        }
        set_extents(&b, r.frag, 0, extents, 8);
        ino_rec(&b.im, r.frag)->size = 8u * BS;
        r.frag_first_data = extents[0].physical;
        const struct sxfs3_extent_index* index =
            (const struct sxfs3_extent_index*)(ino_rec(&b.im, r.frag)->data + sizeof(struct sxfs3_tree_header));
        r.frag_node = index[0].child;
    }
    add_entry(&b, r.root, "frag.bin", r.frag);

    static const char short_target[] = "hello.txt";
    r.link = new_inline(&b, 0, (uint16_t)(SXFS3_MODE_SYMLINK | 0777u), short_target,
                        (uint32_t)strlen(short_target));
    add_entry(&b, r.root, "link", r.link);

    char target[SXFS3_MAX_SYMLINK_TARGET + 1];
    for (uint32_t i = 0; i < SXFS3_MAX_SYMLINK_TARGET; ++i) {
        target[i] = (char)('a' + i % 26u);
        if (i % 20u == 19u) {
            target[i] = '/';
        }
    }
    add_entry(&b, r.root, "longlink", new_symlink_block(&b, 0, target, 200));
    add_entry(&b, r.root, "maxlink", new_symlink_block(&b, 0, target, SXFS3_MAX_SYMLINK_TARGET));

    r.hard = new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), "two names\n", 10);
    ino_rec(&b.im, r.hard)->link_count = 2;
    add_entry(&b, r.root, "hard1", r.hard);
    r.sub = new_dir(&b, 0, r.root, "sub");
    add_entry(&b, r.sub, "hard2", r.hard);

    char long_name[SXFS3_MAX_NAME + 1];
    memset(long_name, 'n', SXFS3_MAX_NAME);
    long_name[SXFS3_MAX_NAME] = '\0';
    add_entry(&b, r.sub, long_name, new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), "", 0));

    new_dir(&b, 0, r.root, "empty");

    r.docs = new_dir(&b, 0, r.root, "docs");
    for (uint32_t i = 0; i < 600; ++i) {
        char name[32];
        char content[16];
        snprintf(name, sizeof(name), "entry-%04u", i);
        snprintf(content, sizeof(content), "%u\n", i);
        add_entry(&b, r.docs, name,
                  new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), content, (uint32_t)strlen(content)));
    }

    /* An orphan: unlinked while open when the volume was last written. */
    r.orphan = new_inode(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u));
    {
        const struct ext extent = {0, write_blocks(&b, 0, 1, 77), 1, 0};
        set_extents(&b, r.orphan, 0, &extent, 1);
        struct sxfs3_inode* orphan = ino_rec(&b.im, r.orphan);
        orphan->size = BS;
        orphan->link_count = 0;
        orphan->parent = 0;
        sb_of(&b.im)->orphan_head = r.orphan;
    }

    if (variant == VARIANT_UNREACHABLE) {
        new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), "lost\n", 5);
    }
    if (variant == VARIANT_REPLAYED) {
        /* The state one transaction later: the only blocks that differ are
         * the ones that transaction would log. */
        sb_of(&b.im)->sequence = 2;
        add_entry(&b, r.root, "replayed.txt",
                  new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), "from the journal\n", 17));
    }

    finish(&b);

    /* Locations the mutations need. */
    {
        const struct sxfs3_extent* extent =
            (const struct sxfs3_extent*)(ino_rec(&b.im, r.root)->data + sizeof(struct sxfs3_tree_header));
        r.root_leaf = extent->physical;
        extent = (const struct sxfs3_extent*)(ino_rec(&b.im, r.docs)->data + sizeof(struct sxfs3_tree_header));
        r.docs_index = extent->physical;
        const struct sxfs3_chunk_table* ct =
            (const struct sxfs3_chunk_table*)blk(&b.im, gd_of(&b.im, 0)->chunk_table);
        const struct sxfs3_chunk_entry* last = &ct->entries[ct->count - 1u];
        r.free_slot_ino = sxfs3_ino_of(last->first_block, (uint32_t)(63 - __builtin_clzll(last->free_mask)));
    }
    if (refs != NULL) {
        *refs = r;
    }
    return b.im;
}

static struct image build_multigroup(void) {
    struct builder b;
    builder_init(&b, 51200, SXFS3_MIN_JOURNAL_BLOCKS, 1);
    const uint64_t root = new_dir(&b, 0, 0, NULL);
    add_entry(&b, root, "near.txt", new_inline(&b, 0, (uint16_t)(SXFS3_MODE_FILE | 0644u), "group 0\n", 8));
    const uint64_t far = new_dir(&b, 1, root, "far");
    const uint64_t data = new_inode(&b, 1, (uint16_t)(SXFS3_MODE_FILE | 0644u));
    const struct ext extent = {0, write_blocks(&b, 1, 3, 5), 3, 0};
    set_extents(&b, data, 1, &extent, 1);
    ino_rec(&b.im, data)->size = 3u * BS - 1u;
    add_entry(&b, far, "data.bin", data);
    finish(&b);
    return b.im;
}

/* Appends one transaction to `before`'s journal holding every block that
 * differs in `after`, outside the journal and the backups. `tear` breaks the
 * commit's payload checksum, as a cut before the payload landed would. */
static void journal_append(struct image* before, const struct image* after, int tear) {
    const struct sxfs3_superblock* sb = sb_of(before);
    const uint32_t seed = seed_of(before);
    const struct sxfs3_journal_superblock* js =
        (const struct sxfs3_journal_superblock*)blk(before, sb->journal_block);
    const uint64_t sequence = js->first_sequence;
    uint64_t tags[SXFS3_JOURNAL_DESC_TAGS];
    uint32_t count = 0;
    for (uint64_t block = 0; block < before->blocks; ++block) {
        if (block >= sb->journal_block && block < sb->journal_block + sb->journal_blocks) {
            continue;
        }
        if (block == sb->backup_superblock[1] ||
            (sb->backup_superblock[0] != 0 && block >= sb->backup_superblock[0] &&
             block <= sb->backup_superblock[0] + sb->gdt_blocks)) {
            continue;
        }
        if (memcmp(blk(before, block), blk(after, block), BS) != 0) {
            if (count == SXFS3_JOURNAL_DESC_TAGS) {
                die("transaction too large for one descriptor");
            }
            tags[count++] = block;
        }
    }
    uint64_t position = js->first_block;
    const uint64_t descriptor_block = sb->journal_block + position;
    struct sxfs3_journal_descriptor* descriptor = (struct sxfs3_journal_descriptor*)blk(before, descriptor_block);
    memset(descriptor, 0, BS);
    descriptor->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_DESC, 0, descriptor_block, sequence, 0};
    descriptor->count = count;
    memcpy(descriptor->tags, tags, count * sizeof(tags[0]));
    reseal_block(before, descriptor_block);
    uint32_t crc = sxfs3_crc32c(seed, descriptor, BS);
    for (uint32_t i = 0; i < count; ++i) {
        ++position;
        memcpy(blk(before, sb->journal_block + position), blk(after, tags[i]), BS);
        crc = sxfs3_crc32c(crc, blk(after, tags[i]), BS);
    }
    ++position;
    const uint64_t commit_block = sb->journal_block + position;
    struct sxfs3_journal_commit* commit = (struct sxfs3_journal_commit*)blk(before, commit_block);
    memset(commit, 0, BS);
    commit->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_COMMIT, 0, commit_block, sequence, 0};
    commit->sequence = sequence;
    commit->time = (uint64_t)kTime + 60u;
    commit->checksum = tear ? crc ^ 1u : crc;
    reseal_block(before, commit_block);
}

/* ===================================================================== */
/* The validator                                                           */
/* ===================================================================== */

struct leaves {
    struct sxfs3_extent* v;
    size_t count;
    size_t capacity;
    uint64_t nodes;
};

struct vinode {
    uint64_t ino;
    struct sxfs3_inode rec;
    uint32_t seen;
    uint8_t reached;
    uint8_t orphan;
    uint8_t processed;
    uint8_t has_crc;
    uint32_t crc;
    struct leaves leaves;
};

struct text {
    char** lines;
    size_t count;
    size_t capacity;
};

struct vctx {
    uint8_t* img; /* working copy: the journal is replayed into it */
    uint64_t img_blocks;
    struct sxfs3_superblock sb;
    uint32_t seed;
    uint8_t* claimed;
    struct vinode* inodes;
    size_t inode_count;
    size_t inode_capacity;
    const char* why;
    struct text tree;
    uint32_t replayed;
    uint32_t leaked;
    uint32_t unreachable;
    uint32_t orphans;
};

#define FAIL(c, message) ((c)->why = (message), 0)

static uint8_t* vblock(struct vctx* c, uint64_t block) {
    if (block >= c->sb.total_blocks || block >= c->img_blocks) {
        return NULL;
    }
    return c->img + block * BS;
}

static int vmarked(struct vctx* c, uint64_t block) {
    const struct sxfs3_group_desc* gd =
        (const struct sxfs3_group_desc*)(c->img + (1u + (block / BPG) / SXFS3_GROUP_DESCS_PER_BLOCK) * BS +
                                         ((block / BPG) % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
    return bit_test(c->img + gd->block_bitmap * BS, (uint32_t)(block % BPG));
}

static int claim(struct vctx* c, uint64_t block, uint64_t count) {
    if (block >= c->sb.total_blocks || count > c->sb.total_blocks - block) {
        return FAIL(c, "a claim outside the volume");
    }
    for (uint64_t i = 0; i < count; ++i) {
        if (c->claimed[block + i]) {
            return FAIL(c, "a block claimed twice");
        }
        c->claimed[block + i] = 1;
        if (!vmarked(c, block + i)) {
            return FAIL(c, "a claimed block is free in its bitmap");
        }
    }
    return 1;
}

static void text_add(struct text* text, const char* line) {
    if (text->count == text->capacity) {
        text->capacity = text->capacity == 0 ? 256 : text->capacity * 2;
        text->lines = realloc(text->lines, text->capacity * sizeof(*text->lines));
        if (text->lines == NULL) {
            die("out of memory");
        }
    }
    text->lines[text->count++] = strdup(line);
}

static int vinode_order(const void* a, const void* b) {
    const uint64_t x = ((const struct vinode*)a)->ino;
    const uint64_t y = ((const struct vinode*)b)->ino;
    return x < y ? -1 : x > y ? 1 : 0;
}

static struct vinode* vfind(struct vctx* c, uint64_t ino) {
    size_t low = 0;
    size_t high = c->inode_count;
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (c->inodes[middle].ino == ino) {
            return &c->inodes[middle];
        }
        if (c->inodes[middle].ino < ino) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return NULL;
}

/* ---- journal ---- */

/* Replays the journal into the working copy. Returns 0 if the journal
 * superblock is invalid (the volume is refused). */
static int replay(struct vctx* c) {
    const uint64_t jb = c->sb.journal_block;
    const uint32_t jn = c->sb.journal_blocks;
    const struct sxfs3_journal_superblock* js = (const struct sxfs3_journal_superblock*)vblock(c, jb);
    if (js == NULL || !sxfs3_block_valid(c->seed, js, SXFS3_KIND_JOURNAL_SB, jb, 0) || js->blocks != jn ||
        js->first_block < 1 || js->first_block >= jn) {
        return 0;
    }
    uint64_t position = js->first_block;
    uint64_t sequence = js->first_sequence;
    uint64_t budget = (uint64_t)jn * 2u;
#define NEXT(p) ((p) + 1u == jn ? 1u : (p) + 1u)
    while (budget > 0) {
        uint64_t scanned = 0;
        uint64_t cursor = position;
        uint64_t tags[4 * SXFS3_JOURNAL_DESC_TAGS];
        uint64_t payload[4 * SXFS3_JOURNAL_DESC_TAGS];
        uint32_t tag_count = 0;
        uint32_t crc = c->seed;
        int committed = 0;
        for (;;) {
            const uint8_t* block = c->img + (jb + cursor) * BS;
            const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)block;
            if (header->sequence != sequence) {
                break;
            }
            if (sxfs3_block_valid(c->seed, block, SXFS3_KIND_JOURNAL_DESC, jb + cursor, 0)) {
                const struct sxfs3_journal_descriptor* descriptor = (const struct sxfs3_journal_descriptor*)block;
                if (descriptor->count == 0 || descriptor->count > SXFS3_JOURNAL_DESC_TAGS ||
                    tag_count + descriptor->count > sizeof(tags) / sizeof(tags[0])) {
                    break;
                }
                crc = sxfs3_crc32c(crc, block, BS);
                int bad_tag = 0;
                for (uint32_t i = 0; i < descriptor->count; ++i) {
                    const uint64_t tag = descriptor->tags[i];
                    if (tag >= c->sb.total_blocks || (tag >= jb && tag < jb + jn)) {
                        bad_tag = 1;
                    }
                    cursor = NEXT(cursor);
                    ++scanned;
                    tags[tag_count] = tag;
                    payload[tag_count] = cursor;
                    ++tag_count;
                    crc = sxfs3_crc32c(crc, c->img + (jb + cursor) * BS, BS);
                }
                if (bad_tag) {
                    break;
                }
                cursor = NEXT(cursor);
                ++scanned;
                if (scanned >= jn) {
                    break;
                }
                continue;
            }
            if (sxfs3_block_valid(c->seed, block, SXFS3_KIND_JOURNAL_COMMIT, jb + cursor, 0) && tag_count > 0) {
                const struct sxfs3_journal_commit* commit = (const struct sxfs3_journal_commit*)block;
                committed = commit->sequence == sequence && commit->checksum == crc;
            }
            break;
        }
        if (!committed) {
            break;
        }
        for (uint32_t i = 0; i < tag_count; ++i) {
            memcpy(c->img + tags[i] * BS, c->img + (jb + payload[i]) * BS, BS);
        }
        ++c->replayed;
        ++sequence;
        position = NEXT(cursor);
        budget = budget > scanned + 1u ? budget - scanned - 1u : 0;
    }
#undef NEXT
    return 1;
}

/* ---- extent trees ---- */

static void leaves_add(struct leaves* leaves, const struct sxfs3_extent* extent) {
    if (leaves->count == leaves->capacity) {
        leaves->capacity = leaves->capacity == 0 ? 8 : leaves->capacity * 2;
        leaves->v = realloc(leaves->v, leaves->capacity * sizeof(*leaves->v));
        if (leaves->v == NULL) {
            die("out of memory");
        }
    }
    leaves->v[leaves->count++] = *extent;
}

static int walk_tree(struct vctx* c, uint64_t ino, const struct sxfs3_tree_header* tree, const uint8_t* entries,
                     uint64_t low, uint64_t high, struct leaves* out) {
    if (tree->depth == 0) {
        const struct sxfs3_extent* extents = (const struct sxfs3_extent*)entries;
        for (uint32_t i = 0; i < tree->count; ++i) {
            if (!sxfs3_extent_valid(&extents[i], c->sb.total_blocks)) {
                return FAIL(c, "an invalid extent");
            }
            if (extents[i].logical < low || extents[i].logical + extents[i].length > high) {
                return FAIL(c, "an extent outside its parent's range");
            }
            leaves_add(out, &extents[i]);
        }
        return 1;
    }
    const struct sxfs3_extent_index* index = (const struct sxfs3_extent_index*)entries;
    if (tree->count == 0) {
        return FAIL(c, "an empty index node");
    }
    for (uint32_t i = 0; i < tree->count; ++i) {
        const uint64_t start = index[i].logical;
        const uint64_t end = i + 1u < tree->count ? index[i + 1u].logical : high;
        if (index[i].reserved != 0 || start < low || start >= end || end > high) {
            return FAIL(c, "index entries out of order");
        }
        const uint8_t* block = vblock(c, index[i].child);
        if (block == NULL || !sxfs3_block_valid(c->seed, block, SXFS3_KIND_EXTENT_NODE, index[i].child, ino)) {
            return FAIL(c, "an invalid extent node");
        }
        const struct sxfs3_extent_node* node = (const struct sxfs3_extent_node*)block;
        if (!sxfs3_tree_header_valid(&node->tree, SXFS3_NODE_EXTENTS) || node->tree.depth + 1u != tree->depth ||
            node->tree.count == 0) {
            return FAIL(c, "an invalid extent node header");
        }
        if (!claim(c, index[i].child, 1)) {
            return 0;
        }
        ++out->nodes;
        if (!walk_tree(c, ino, &node->tree, (const uint8_t*)node->entries, start, end, out)) {
            return 0;
        }
    }
    return 1;
}

static int validate_xattr(struct vctx* c, uint64_t ino, uint64_t location) {
    const uint8_t* block = vblock(c, location);
    if (block == NULL || !sxfs3_block_valid(c->seed, block, SXFS3_KIND_XATTR, location, ino)) {
        return FAIL(c, "an invalid xattr block");
    }
    const struct sxfs3_xattr_block* xattr = (const struct sxfs3_xattr_block*)block;
    if (xattr->used > SXFS3_XATTR_AREA || xattr->used % 4u != 0) {
        return FAIL(c, "an xattr block's used size");
    }
    uint32_t offset = 0;
    uint32_t entries = 0;
    while (offset < xattr->used) {
        if (xattr->used - offset < SXFS3_XATTR_ENTRY_HEADER) {
            return FAIL(c, "a truncated xattr entry");
        }
        const uint8_t* entry = xattr->area + offset;
        const uint32_t name_length = entry[1];
        const uint32_t value_length = (uint32_t)entry[2] | ((uint32_t)entry[3] << 8);
        const uint32_t size = (SXFS3_XATTR_ENTRY_HEADER + name_length + value_length + 3u) & ~3u;
        if (entry[0] < SXFS3_XATTR_NS_USER || entry[0] > SXFS3_XATTR_NS_WIN32 || name_length == 0 ||
            size > xattr->used - offset) {
            return FAIL(c, "an invalid xattr entry");
        }
        offset += size;
        ++entries;
    }
    for (uint32_t i = xattr->used; i < SXFS3_XATTR_AREA; ++i) {
        if (xattr->area[i] != 0) {
            return FAIL(c, "bytes past an xattr block's entries");
        }
    }
    return entries == xattr->count ? 1 : FAIL(c, "an xattr block's entry count");
}

/* Claims what an inode owns and checks its tree and allocated_blocks. */
static int process_blocks(struct vctx* c, struct vinode* vi) {
    if (vi->processed) {
        return 1;
    }
    vi->processed = 1;
    uint64_t owned = 0;
    if (vi->rec.xattr_block != 0) {
        if (!validate_xattr(c, vi->ino, vi->rec.xattr_block) || !claim(c, vi->rec.xattr_block, 1)) {
            return 0;
        }
        owned = 1;
    }
    if ((vi->rec.flags & SXFS3_INODE_INLINE) == 0) {
        const struct sxfs3_tree_header* tree = (const struct sxfs3_tree_header*)vi->rec.data;
        if (!sxfs3_tree_header_valid(tree, SXFS3_ROOT_EXTENTS)) {
            return FAIL(c, "an invalid tree root");
        }
        if (!walk_tree(c, vi->ino, tree, vi->rec.data + sizeof(*tree), 0, UINT64_MAX / BS, &vi->leaves)) {
            return 0;
        }
        for (size_t i = 0; i < vi->leaves.count; ++i) {
            const struct sxfs3_extent* e = &vi->leaves.v[i];
            if (i > 0 && vi->leaves.v[i - 1].logical + vi->leaves.v[i - 1].length > e->logical) {
                return FAIL(c, "overlapping extents");
            }
            if (!claim(c, e->physical, e->length)) {
                return 0;
            }
            owned += e->length;
        }
        owned += vi->leaves.nodes;
    }
    return owned == vi->rec.allocated_blocks ? 1 : FAIL(c, "allocated_blocks disagrees with the tree");
}

/* The physical block of file block `logical`, or 0 for a hole or an
 * unwritten extent (both read as zeros). */
static uint64_t map_block(const struct vinode* vi, uint64_t logical) {
    for (size_t i = 0; i < vi->leaves.count; ++i) {
        const struct sxfs3_extent* e = &vi->leaves.v[i];
        if (logical >= e->logical && logical < e->logical + e->length) {
            return (e->flags & SXFS3_EXTENT_UNWRITTEN) != 0 ? 0 : e->physical + (logical - e->logical);
        }
    }
    return 0;
}

static uint32_t content_crc(struct vctx* c, struct vinode* vi) {
    if (vi->has_crc) {
        return vi->crc;
    }
    uint32_t crc = 0;
    if ((vi->rec.flags & SXFS3_INODE_INLINE) != 0) {
        crc = sxfs3_crc32c(0, vi->rec.data, vi->rec.size);
    } else {
        static const uint8_t zero[BS];
        for (uint64_t offset = 0; offset < vi->rec.size; offset += BS) {
            const uint64_t physical = map_block(vi, offset / BS);
            const uint64_t length = vi->rec.size - offset < BS ? vi->rec.size - offset : BS;
            crc = sxfs3_crc32c(crc, physical == 0 ? zero : c->img + physical * BS, length);
        }
    }
    vi->has_crc = 1;
    vi->crc = crc;
    return crc;
}

static void emit(struct vctx* c, const char* path, struct vinode* vi) {
    char line[1400];
    const uint32_t type = sxfs3_mode_type(vi->rec.mode);
    char crc[16] = "-";
    if (type != SXFS3_MODE_DIRECTORY) {
        snprintf(crc, sizeof(crc), "%08x", content_crc(c, vi));
    }
    snprintf(line, sizeof(line), "%s %c %04o %u %u %" PRIu64 " %u %" PRIu64 " %u %" PRId64 ".%09u %s", path,
             type == SXFS3_MODE_DIRECTORY ? 'd' : type == SXFS3_MODE_SYMLINK ? 'l' : 'f',
             vi->rec.mode & SXFS3_MODE_PERMISSIONS, vi->rec.uid, vi->rec.gid, vi->rec.size, vi->rec.link_count,
             vi->ino, vi->rec.generation, vi->rec.mtime, vi->rec.mtime_ns, crc);
    text_add(&c->tree, line);
}

/* ---- directories ---- */

struct name_ref {
    const char* name;
    uint32_t length;
};

static int name_order(const void* a, const void* b) {
    const struct name_ref* x = (const struct name_ref*)a;
    const struct name_ref* y = (const struct name_ref*)b;
    const uint32_t length = x->length < y->length ? x->length : y->length;
    const int order = memcmp(x->name, y->name, length);
    return order != 0 ? order : (int)x->length - (int)y->length;
}

static int walk_dir(struct vctx* c, struct vinode* dir, const char* path);

/* The index entries that led to a leaf: every name in it must hash into
 * each one's range. */
struct index_path {
    const struct sxfs3_dir_index* index[2];
    uint32_t entry[2];
    uint32_t depth;
};

static int walk_leaf(struct vctx* c, struct vinode* dir, const char* path, uint64_t logical,
                     const struct index_path* route, struct name_ref** names, size_t* name_count,
                     size_t* name_capacity) {
    const uint64_t location = map_block(dir, logical);
    const uint8_t* block = location == 0 ? NULL : vblock(c, location);
    if (block == NULL || !sxfs3_block_valid(c->seed, block, SXFS3_KIND_DIR_LEAF, location, dir->ino)) {
        return FAIL(c, "an invalid directory leaf");
    }
    uint32_t offset = sizeof(struct sxfs3_block_header);
    while (offset < BS) {
        const uint32_t length = sxfs3_dir_record_check(block, offset);
        if (length == 0) {
            return FAIL(c, "a malformed directory record");
        }
        const struct sxfs3_dir_record* record = (const struct sxfs3_dir_record*)(block + offset);
        const char* name = (const char*)block + offset + SXFS3_DIR_RECORD_HEADER;
        offset += length;
        if (record->ino == 0) {
            continue;
        }
        if (route != NULL) {
            const uint32_t hash = sxfs3_name_hash(&c->sb, name, record->name_length);
            for (uint32_t i = 0; i < route->depth; ++i) {
                if (!sxfs3_dir_index_covers(route->index[i], route->entry[i], hash)) {
                    return FAIL(c, "a name in a leaf its hash does not lead to");
                }
            }
        }
        if (*name_count == *name_capacity) {
            *name_capacity = *name_capacity == 0 ? 64 : *name_capacity * 2;
            *names = realloc(*names, *name_capacity * sizeof(**names));
            if (*names == NULL) {
                die("out of memory");
            }
        }
        (*names)[(*name_count)++] = (struct name_ref){name, record->name_length};
        struct vinode* target = vfind(c, record->ino);
        if (target == NULL) {
            return FAIL(c, "an entry naming a free inode");
        }
        if (target->rec.link_count == 0) {
            return FAIL(c, "an entry naming an inode with no links");
        }
        if (record->type != sxfs3_dirent_type_of(target->rec.mode)) {
            return FAIL(c, "an entry whose type is not its inode's");
        }
        char child[1400];
        if (strlen(path) + record->name_length + 2u > sizeof(child)) {
            return FAIL(c, "a path too deep for the walker");
        }
        snprintf(child, sizeof(child), "%s%s%.*s", path, strcmp(path, "/") == 0 ? "" : "/", (int)record->name_length,
                 name);
        if (record->type == SXFS3_DT_DIRECTORY) {
            if (target->reached) {
                return FAIL(c, "a directory with two names");
            }
            if (target->rec.parent != dir->ino) {
                return FAIL(c, "a directory whose parent is not the directory naming it");
            }
            target->reached = 1;
            if (!walk_dir(c, target, child)) {
                return 0;
            }
        } else {
            ++target->seen;
            target->reached = 1;
            if (!process_blocks(c, target)) {
                return 0;
            }
            emit(c, child, target);
        }
    }
    return 1;
}

static int walk_dir(struct vctx* c, struct vinode* dir, const char* path) {
    if (dir->rec.link_count != 1) {
        return FAIL(c, "a reachable directory without exactly one link");
    }
    if (!process_blocks(c, dir)) {
        return 0;
    }
    emit(c, path, dir);
    const uint64_t blocks = dir->rec.size / BS;
    uint64_t next = 0;
    for (size_t i = 0; i < dir->leaves.count; ++i) {
        const struct sxfs3_extent* e = &dir->leaves.v[i];
        if (e->logical != next || (e->flags & SXFS3_EXTENT_UNWRITTEN) != 0) {
            return FAIL(c, "a directory with a hole or an unwritten extent");
        }
        next += e->length;
    }
    if (next != blocks) {
        return FAIL(c, "a directory's size disagrees with its extents");
    }
    struct name_ref* names = NULL;
    size_t name_count = 0;
    size_t name_capacity = 0;
    int ok = 1;
    const int indexed = (dir->rec.flags & SXFS3_INODE_INDEXED) != 0;
    if (blocks == 0) {
        ok = !indexed ? 1 : FAIL(c, "an empty indexed directory");
    } else if (!indexed) {
        ok = blocks == 1 ? walk_leaf(c, dir, path, 0, NULL, &names, &name_count, &name_capacity)
                         : FAIL(c, "a directory of several blocks without an index");
    } else {
        uint8_t* used = xcalloc(blocks, 1);
        const uint64_t root_location = map_block(dir, 0);
        const uint8_t* root_block = vblock(c, root_location);
        const struct sxfs3_dir_index* root = (const struct sxfs3_dir_index*)root_block;
        if (blocks < 2 || root_block == NULL ||
            !sxfs3_block_valid(c->seed, root_block, SXFS3_KIND_DIR_INDEX, root_location, dir->ino) ||
            !sxfs3_dir_index_valid(root)) {
            ok = FAIL(c, "an invalid directory index");
        }
        used[0] = 1;
        for (uint32_t i = 0; ok && i < root->count; ++i) {
            const uint32_t target = root->entries[i].logical_block;
            if (target == 0 || target >= blocks || used[target]) {
                ok = FAIL(c, "an index entry pointing at a wrong block");
                break;
            }
            used[target] = 1;
            struct index_path route = {{root, NULL}, {i, 0}, 1};
            if (root->depth == 0) {
                ok = walk_leaf(c, dir, path, target, &route, &names, &name_count, &name_capacity);
                continue;
            }
            const uint64_t node_location = map_block(dir, target);
            const uint8_t* node_block = vblock(c, node_location);
            const struct sxfs3_dir_index* node = (const struct sxfs3_dir_index*)node_block;
            if (node_block == NULL ||
                !sxfs3_block_valid(c->seed, node_block, SXFS3_KIND_DIR_INDEX, node_location, dir->ino) ||
                !sxfs3_dir_index_valid(node) || node->depth != 0) {
                ok = FAIL(c, "an invalid directory index node");
                break;
            }
            for (uint32_t j = 0; ok && j < node->count; ++j) {
                const uint32_t leaf = node->entries[j].logical_block;
                if (leaf == 0 || leaf >= blocks || used[leaf]) {
                    ok = FAIL(c, "an index entry pointing at a wrong block");
                    break;
                }
                used[leaf] = 1;
                route.index[1] = node;
                route.entry[1] = j;
                route.depth = 2;
                ok = walk_leaf(c, dir, path, leaf, &route, &names, &name_count, &name_capacity);
            }
        }
        for (uint64_t i = 0; ok && i < blocks; ++i) {
            if (!used[i]) {
                ok = FAIL(c, "a directory block no index entry reaches");
            }
        }
        free(used);
    }
    if (ok && name_count > 1) {
        qsort(names, name_count, sizeof(*names), name_order);
        for (size_t i = 1; i < name_count; ++i) {
            if (name_order(&names[i - 1], &names[i]) == 0) {
                ok = FAIL(c, "a name twice in one directory");
                break;
            }
        }
    }
    free(names);
    return ok;
}

/* ---- the whole volume ---- */

static int load_inodes(struct vctx* c) {
    for (uint32_t g = 0; g < c->sb.group_count; ++g) {
        const struct sxfs3_group_desc* gd =
            (const struct sxfs3_group_desc*)(c->img + (1u + g / SXFS3_GROUP_DESCS_PER_BLOCK) * BS +
                                             (g % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
        const uint64_t first = (uint64_t)g * BPG;
        const uint32_t group_blocks = sxfs3_group_blocks(c->sb.total_blocks, g);
        uint32_t chunks = 0;
        uint32_t free_inodes = 0;
        uint64_t tables = 0;
        for (uint64_t table = gd->chunk_table; table != 0;) {
            if (++tables > group_blocks) {
                return FAIL(c, "a chunk table chain that loops");
            }
            const uint8_t* block = vblock(c, table);
            if (block == NULL || table < first || table >= first + group_blocks ||
                !sxfs3_block_valid(c->seed, block, SXFS3_KIND_CHUNK_TABLE, table, 0)) {
                return FAIL(c, "an invalid chunk table");
            }
            const struct sxfs3_chunk_table* ct = (const struct sxfs3_chunk_table*)block;
            if (ct->count > SXFS3_CHUNK_TABLE_ENTRIES || ct->reserved != 0 || !claim(c, table, 1)) {
                return c->why != NULL ? 0 : FAIL(c, "an invalid chunk table");
            }
            for (uint32_t i = 0; i < ct->count; ++i) {
                const struct sxfs3_chunk_entry* entry = &ct->entries[i];
                if (entry->reserved != 0 || entry->first_block % SXFS3_CHUNK_BLOCKS != 0 ||
                    entry->first_block + SXFS3_CHUNK_BLOCKS > group_blocks) {
                    return FAIL(c, "an invalid chunk entry");
                }
                const uint64_t chunk = first + entry->first_block;
                if (!claim(c, chunk, SXFS3_CHUNK_BLOCKS)) {
                    return 0;
                }
                ++chunks;
                for (uint32_t slot = 0; slot < SXFS3_CHUNK_INODES; ++slot) {
                    const uint64_t ino = sxfs3_ino_of(chunk, slot);
                    const struct sxfs3_inode* inode =
                        (const struct sxfs3_inode*)(c->img + sxfs3_ino_block(ino) * BS + sxfs3_ino_offset(ino));
                    if ((entry->free_mask >> slot) & 1u) {
                        ++free_inodes;
                        if (!sxfs3_inode_is_free(inode)) {
                            return FAIL(c, "a slot marked free holds an inode");
                        }
                        continue;
                    }
                    if (!sxfs3_inode_valid(c->seed, ino, inode)) {
                        return FAIL(c, "an invalid inode");
                    }
                    if (c->inode_count == c->inode_capacity) {
                        c->inode_capacity = c->inode_capacity == 0 ? 1024 : c->inode_capacity * 2;
                        c->inodes = realloc(c->inodes, c->inode_capacity * sizeof(*c->inodes));
                        if (c->inodes == NULL) {
                            die("out of memory");
                        }
                    }
                    struct vinode* vi = &c->inodes[c->inode_count++];
                    memset(vi, 0, sizeof(*vi));
                    vi->ino = ino;
                    vi->rec = *inode;
                }
            }
            table = ct->next;
        }
        if (chunks != gd->chunk_count || free_inodes != gd->free_inodes) {
            return FAIL(c, "a group's inode counts disagree with its chunks");
        }
    }
    qsort(c->inodes, c->inode_count, sizeof(*c->inodes), vinode_order);
    return 1;
}

static int line_order(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

/* Validates an image and appends its report to `out`. */
static void validate(const struct image* source, struct text* out) {
    struct vctx context;
    struct vctx* c = &context;
    memset(c, 0, sizeof(*c));
    c->img = xcalloc(source->blocks, BS);
    memcpy(c->img, source->data, source->blocks * BS);
    c->img_blocks = source->blocks;
    const char* verdict = NULL;

    memcpy(&c->sb, c->img, sizeof(c->sb));
    enum sxfs3_mount_class mount = sxfs3_superblock_class(&c->sb);
    if (mount == SXFS3_MOUNT_REFUSED || c->sb.total_blocks > c->img_blocks) {
        verdict = "refused";
        goto done;
    }
    c->seed = sxfs3_volume_seed(&c->sb);
    if (!replay(c)) {
        verdict = "refused";
        goto done;
    }
    memcpy(&c->sb, c->img, sizeof(c->sb));
    mount = sxfs3_superblock_class(&c->sb);
    if (mount == SXFS3_MOUNT_REFUSED || c->sb.total_blocks > c->img_blocks) {
        verdict = "refused";
        goto done;
    }
    c->seed = sxfs3_volume_seed(&c->sb);
    for (uint32_t g = 0; g < c->sb.group_count; ++g) {
        const struct sxfs3_group_desc* gd =
            (const struct sxfs3_group_desc*)(c->img + (1u + g / SXFS3_GROUP_DESCS_PER_BLOCK) * BS +
                                             (g % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
        if (!sxfs3_group_desc_valid(&c->sb, g, gd) ||
            gd->bitmap_checksum != sxfs3_bitmap_checksum(c->seed, c->img + gd->block_bitmap * BS)) {
            verdict = "refused";
            goto done;
        }
    }

    c->claimed = xcalloc(c->sb.total_blocks, 1);
    verdict = "corrupt";
    for (int i = 0; i < 2; ++i) {
        const uint64_t backup = c->sb.backup_superblock[i];
        if (backup == 0) {
            continue;
        }
        struct sxfs3_superblock copy;
        memcpy(&copy, c->img + backup * BS, sizeof(copy));
        if (sxfs3_superblock_class(&copy) == SXFS3_MOUNT_REFUSED || memcmp(copy.uuid, c->sb.uuid, 16) != 0) {
            c->why = "a damaged backup superblock";
            goto done;
        }
        if (!claim(c, backup, i == 0 ? 1u + c->sb.gdt_blocks : 1u)) {
            goto done;
        }
    }
    if (!claim(c, 0, 1) || !claim(c, c->sb.gdt_block, c->sb.gdt_blocks) ||
        !claim(c, c->sb.journal_block, c->sb.journal_blocks)) {
        goto done;
    }
    for (uint32_t g = 0; g < c->sb.group_count; ++g) {
        const struct sxfs3_group_desc* gd =
            (const struct sxfs3_group_desc*)(c->img + (1u + g / SXFS3_GROUP_DESCS_PER_BLOCK) * BS +
                                             (g % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
        if (!claim(c, gd->block_bitmap, 1)) {
            goto done;
        }
    }
    if (!load_inodes(c)) {
        goto done;
    }

    for (uint64_t ino = c->sb.orphan_head; ino != 0;) {
        struct vinode* vi = vfind(c, ino);
        if (vi == NULL || vi->rec.link_count != 0 || vi->orphan) {
            c->why = "an invalid orphan list";
            goto done;
        }
        vi->orphan = 1;
        ++c->orphans;
        ino = vi->rec.parent;
    }

    struct vinode* root = vfind(c, c->sb.root_ino);
    if (root == NULL || sxfs3_mode_type(root->rec.mode) != SXFS3_MODE_DIRECTORY || root->rec.parent != root->ino) {
        c->why = "an invalid root";
        goto done;
    }
    root->reached = 1;
    if (!walk_dir(c, root, "/")) {
        goto done;
    }
    for (size_t i = 0; i < c->inode_count; ++i) {
        struct vinode* vi = &c->inodes[i];
        if (vi->reached) {
            if (sxfs3_mode_type(vi->rec.mode) != SXFS3_MODE_DIRECTORY && vi->seen != vi->rec.link_count) {
                c->why = "a link count that is not the number of names";
                goto done;
            }
            continue;
        }
        if (!vi->orphan && vi->rec.link_count == 0) {
            c->why = "an inode with no links outside the orphan list";
            goto done;
        }
        if (!vi->orphan) {
            ++c->unreachable;
        }
        if (!process_blocks(c, vi)) {
            goto done;
        }
    }

    for (uint32_t g = 0; g < c->sb.group_count; ++g) {
        const struct sxfs3_group_desc* gd =
            (const struct sxfs3_group_desc*)(c->img + (1u + g / SXFS3_GROUP_DESCS_PER_BLOCK) * BS +
                                             (g % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
        const uint8_t* bitmap = c->img + gd->block_bitmap * BS;
        const uint32_t blocks = sxfs3_group_blocks(c->sb.total_blocks, g);
        uint32_t free_blocks = 0;
        uint32_t run = 0;
        uint32_t largest = 0;
        for (uint32_t i = 0; i < BPG; ++i) {
            const int marked = bit_test(bitmap, i);
            if (i >= blocks) {
                if (!marked) {
                    c->why = "a clear bit past the end of a short group";
                    goto done;
                }
                continue;
            }
            if (marked) {
                run = 0;
                if (!c->claimed[(uint64_t)g * BPG + i]) {
                    ++c->leaked;
                }
            } else {
                ++free_blocks;
                if (++run > largest) {
                    largest = run;
                }
            }
        }
        if (free_blocks != gd->free_blocks || gd->largest_free_run > largest) {
            c->why = "a group's free-space summary disagrees with its bitmap";
            goto done;
        }
    }
    verdict = mount == SXFS3_MOUNT_READ_ONLY ? "readonly" : "ok";

done : {
    char line[128];
    snprintf(line, sizeof(line), "verdict %s", verdict);
    text_add(out, line);
    if (strcmp(verdict, "ok") == 0 || strcmp(verdict, "readonly") == 0) {
        snprintf(line, sizeof(line), "inodes %zu", c->inode_count);
        text_add(out, line);
        snprintf(line, sizeof(line), "orphans %u", c->orphans);
        text_add(out, line);
        snprintf(line, sizeof(line), "unreachable %u", c->unreachable);
        text_add(out, line);
        snprintf(line, sizeof(line), "leaked %u", c->leaked);
        text_add(out, line);
        snprintf(line, sizeof(line), "replayed %u", c->replayed);
        text_add(out, line);
        text_add(out, "tree");
        qsort(c->tree.lines, c->tree.count, sizeof(*c->tree.lines), line_order);
        for (size_t i = 0; i < c->tree.count; ++i) {
            text_add(out, c->tree.lines[i]);
        }
    } else if (c->why != NULL && getenv("SXFS3_FIXTURE_VERBOSE") != NULL) {
        fprintf(stderr, "  (%s)\n", c->why);
    }
}
    for (size_t i = 0; i < c->tree.count; ++i) {
        free(c->tree.lines[i]);
    }
    free(c->tree.lines);
    for (size_t i = 0; i < c->inode_count; ++i) {
        free(c->inodes[i].leaves.v);
    }
    free(c->inodes);
    free(c->claimed);
    free(c->img);
}

/* ===================================================================== */
/* The fixtures                                                            */
/* ===================================================================== */

struct fixture_run {
    const char* out_dir;
    FILE* manifest;
    int failures;
    int count;
};

static void text_free(struct text* text) {
    for (size_t i = 0; i < text->count; ++i) {
        free(text->lines[i]);
    }
    free(text->lines);
    memset(text, 0, sizeof(*text));
}

static void check(struct fixture_run* run, const char* name, const char* expected, struct image* im,
                  const char* expect_line) {
    struct text report = {0};
    validate(im, &report);
    char want[64];
    snprintf(want, sizeof(want), "verdict %s", expected);
    int ok = report.count > 0 && strcmp(report.lines[0], want) == 0;
    if (ok && expect_line != NULL) {
        ok = 0;
        for (size_t i = 0; i < report.count; ++i) {
            ok |= strcmp(report.lines[i], expect_line) == 0;
        }
    }
    /* A v3 volume must never pass the v2 validator, at either of v2's
     * superblock positions. */
    if (sxfs_superblock_valid((const struct sxfs_superblock*)im->data) ||
        sxfs_superblock_valid((const struct sxfs_superblock*)(im->data + SXFS_SECTOR_SIZE))) {
        fprintf(stderr, "FAIL %s: the v2 validator accepts a v3 image\n", name);
        ok = 0;
    }
    ++run->count;
    if (!ok) {
        ++run->failures;
        fprintf(stderr, "FAIL %s: expected %s%s%s, got %s\n", name, want, expect_line ? " with " : "",
                expect_line ? expect_line : "", report.count > 0 ? report.lines[0] : "nothing");
    }
    if (run->out_dir != NULL) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s.img", run->out_dir, name);
        write_image(path, im);
        snprintf(path, sizeof(path), "%s/%s.c.txt", run->out_dir, name);
        FILE* file = fopen(path, "w");
        if (file == NULL) {
            die("cannot write %s", path);
        }
        for (size_t i = 0; i < report.count; ++i) {
            fprintf(file, "%s\n", report.lines[i]);
        }
        fclose(file);
        fprintf(run->manifest, "%s %s\n", name, expected);
    }
    text_free(&report);
}

/* A copy of `base` with one change, checked and freed. */
#define MUTATE(name, expected, body)                    \
    do {                                                \
        struct image m = image_copy(&base);             \
        struct image* im = &m;                          \
        (void)im;                                       \
        body;                                           \
        check(run, name, expected, &m, NULL);           \
        image_free(&m);                                 \
    } while (0)

static struct sxfs3_dir_record* find_record(const struct image* im, uint64_t leaf, const char* name) {
    uint8_t* block = blk(im, leaf);
    for (uint32_t offset = sizeof(struct sxfs3_block_header); offset < BS;) {
        struct sxfs3_dir_record* record = (struct sxfs3_dir_record*)(block + offset);
        if (record->ino != 0 && record->name_length == strlen(name) &&
            memcmp(block + offset + SXFS3_DIR_RECORD_HEADER, name, record->name_length) == 0) {
            return record;
        }
        if (record->record_length == 0) {
            break;
        }
        offset += record->record_length;
    }
    die("no record %s in block %" PRIu64, name, leaf);
    return NULL;
}

static void run_fixtures(struct fixture_run* run) {
    struct refs r;
    struct image base = build_basic(VARIANT_BASE, &r);

    /* --- valid ----------------------------------------------------------- */
    check(run, "basic", "ok", &base, "orphans 1");
    {
        struct image multigroup = build_multigroup();
        check(run, "multigroup", "ok", &multigroup, "leaked 0");
        image_free(&multigroup);
    }
    {
        struct image unreachable = build_basic(VARIANT_UNREACHABLE, NULL);
        check(run, "unreachable-inode", "ok", &unreachable, "unreachable 1");
        image_free(&unreachable);
    }
    {
        struct image after = build_basic(VARIANT_REPLAYED, NULL);
        struct image pending = image_copy(&base);
        journal_append(&pending, &after, 0);
        check(run, "journal-replay", "ok", &pending, "replayed 1");
        image_free(&pending);
        struct image torn = image_copy(&base);
        journal_append(&torn, &after, 1);
        check(run, "journal-torn", "ok", &torn, "replayed 0");
        image_free(&torn);
        image_free(&after);
    }
    MUTATE("compat-feature", "ok", {
        sb_of(im)->compat |= 1ull << 40;
        reseal_sb(im);
    });
    MUTATE("ro-compat-feature", "readonly", {
        sb_of(im)->ro_compat |= 1ull << 40;
        reseal_sb(im);
    });
    MUTATE("leaked-block", "ok", {
        const uint64_t block = sb_of(im)->total_blocks - 2u;
        set_marked(im, block, 1);
        refresh_gd(im, 0);
    });

    /* --- refused --------------------------------------------------------- */
    MUTATE("sb-checksum", "refused", { sb_of(im)->checksum ^= 1u; });
    MUTATE("sb-version-2", "refused", {
        sb_of(im)->version = 2;
        reseal_sb(im);
    });
    MUTATE("sb-block-size", "refused", {
        sb_of(im)->block_size = 8192;
        reseal_sb(im);
    });
    MUTATE("sb-group-count", "refused", {
        sb_of(im)->group_count = 2;
        reseal_sb(im);
    });
    MUTATE("sb-backup-location", "refused", {
        sb_of(im)->backup_superblock[1] -= 1u;
        reseal_sb(im);
    });
    MUTATE("incompat-feature", "refused", {
        sb_of(im)->incompat |= 1ull << 40;
        reseal_sb(im);
    });
    MUTATE("gd-checksum", "refused", { gd_of(im, 0)->checksum ^= 1u; });
    MUTATE("gd-reserved", "refused", {
        gd_of(im, 0)->reserved[3] = 1;
        reseal_gd(im, 0);
    });
    MUTATE("bitmap-checksum", "refused", { set_marked(im, sb_of(im)->total_blocks - 2u, 1); });
    MUTATE("journal-sb", "refused", {
        struct sxfs3_journal_superblock* js =
            (struct sxfs3_journal_superblock*)blk(im, sb_of(im)->journal_block);
        js->first_block = 0;
        reseal_block(im, sb_of(im)->journal_block);
    });

    /* --- corrupt --------------------------------------------------------- */
    MUTATE("backup-damaged", "corrupt", { blk(im, sb_of(im)->backup_superblock[1])[20] ^= 1u; });
    MUTATE("inode-checksum", "corrupt", { ino_rec(im, r.hello)->mtime ^= 1; });
    MUTATE("inode-number", "corrupt", {
        ino_rec(im, r.hello)->ino += 1u;
        reseal_inode(im, r.hello);
    });
    MUTATE("inode-inline-oversize", "corrupt", {
        ino_rec(im, r.hello)->size = 200;
        reseal_inode(im, r.hello);
    });
    MUTATE("extent-misdirected", "corrupt", {
        ((struct sxfs3_block_header*)blk(im, r.frag_node))->block += 1u;
        reseal_block(im, r.frag_node);
    });
    MUTATE("extent-owner", "corrupt", {
        ((struct sxfs3_block_header*)blk(im, r.frag_node))->owner = r.hello;
        reseal_block(im, r.frag_node);
    });
    MUTATE("extent-overlap", "corrupt", {
        ((struct sxfs3_extent_node*)blk(im, r.frag_node))->entries[1].logical = 0;
        reseal_block(im, r.frag_node);
    });
    MUTATE("cross-link", "corrupt", {
        struct sxfs3_extent* extent =
            (struct sxfs3_extent*)(ino_rec(im, r.big)->data + sizeof(struct sxfs3_tree_header));
        extent[2].physical = r.frag_first_data;
        reseal_inode(im, r.big);
    });
    MUTATE("unmarked-claim", "corrupt", {
        set_marked(im, r.frag_first_data, 0);
        refresh_gd(im, 0);
    });
    MUTATE("allocated-blocks", "corrupt", {
        ino_rec(im, r.big)->allocated_blocks += 1u;
        reseal_inode(im, r.big);
    });
    MUTATE("dirent-coverage", "corrupt", {
        find_record(im, r.root_leaf, "hello.txt")->record_length += 8u;
        reseal_block(im, r.root_leaf);
    });
    MUTATE("dirent-duplicate", "corrupt", {
        struct sxfs3_dir_record* record = find_record(im, r.root_leaf, "hard1");
        memcpy((uint8_t*)record + SXFS3_DIR_RECORD_HEADER, "empty", 5);
        reseal_block(im, r.root_leaf);
    });
    MUTATE("dirent-dot", "corrupt", {
        struct sxfs3_dir_record* record = find_record(im, r.root_leaf, "link");
        record->name_length = 1;
        memcpy((uint8_t*)record + SXFS3_DIR_RECORD_HEADER, ".\0\0\0", 4);
        reseal_block(im, r.root_leaf);
    });
    MUTATE("dirent-type", "corrupt", {
        find_record(im, r.root_leaf, "hello.txt")->type = SXFS3_DT_DIRECTORY;
        reseal_block(im, r.root_leaf);
    });
    MUTATE("dirent-free-inode", "corrupt", {
        find_record(im, r.root_leaf, "link")->ino = r.free_slot_ino;
        reseal_block(im, r.root_leaf);
    });
    MUTATE("index-wrong-leaf", "corrupt", {
        struct sxfs3_dir_index* index = (struct sxfs3_dir_index*)blk(im, r.docs_index);
        const uint32_t first = index->entries[1].logical_block;
        index->entries[1].logical_block = index->entries[2].logical_block;
        index->entries[2].logical_block = first;
        reseal_block(im, r.docs_index);
    });
    MUTATE("dir-size", "corrupt", {
        ino_rec(im, r.docs)->size += BS;
        reseal_inode(im, r.docs);
    });
    MUTATE("dir-parent", "corrupt", {
        ino_rec(im, r.sub)->parent = r.docs;
        reseal_inode(im, r.sub);
    });
    MUTATE("link-count", "corrupt", {
        ino_rec(im, r.hard)->link_count = 1;
        reseal_inode(im, r.hard);
    });
    MUTATE("orphan-linked", "corrupt", {
        ino_rec(im, r.orphan)->link_count = 1;
        reseal_inode(im, r.orphan);
    });
    MUTATE("chunk-mask", "corrupt", {
        struct sxfs3_chunk_table* ct = (struct sxfs3_chunk_table*)blk(im, gd_of(im, 0)->chunk_table);
        for (uint32_t i = 0; i < ct->count; ++i) {
            if (sxfs3_ino_of(ct->entries[i].first_block, 0) == sxfs3_ino_of(sxfs3_ino_chunk(r.hello), 0)) {
                ct->entries[i].free_mask |= 1ull << sxfs3_ino_slot(r.hello);
            }
        }
        reseal_block(im, gd_of(im, 0)->chunk_table);
        refresh_gd(im, 0);
    });
    MUTATE("xattr-namespace", "corrupt", {
        const uint64_t block = ino_rec(im, r.hello)->xattr_block;
        ((struct sxfs3_xattr_block*)blk(im, block))->area[0] = 9;
        reseal_block(im, block);
    });
    MUTATE("gd-free-count", "corrupt", {
        gd_of(im, 0)->free_blocks -= 1u;
        reseal_gd(im, 0);
    });
    MUTATE("gd-largest-run", "corrupt", {
        gd_of(im, 0)->largest_free_run = gd_of(im, 0)->free_blocks;
        reseal_gd(im, 0);
    });

    image_free(&base);
}

int main(int argc, char** argv) {
    struct fixture_run run = {0};
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            run.out_dir = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--out DIR]\n", argv[0]);
            return 2;
        }
    }
    if (run.out_dir != NULL) {
        char path[4096];
        mkdir(run.out_dir, 0755);
        snprintf(path, sizeof(path), "%s/manifest.txt", run.out_dir);
        run.manifest = fopen(path, "w");
        if (run.manifest == NULL) {
            die("cannot write %s", path);
        }
    }
    run_fixtures(&run);
    if (run.manifest != NULL) {
        fclose(run.manifest);
    }
    printf("sxfs3 fixtures: %d checked, %d failed\n", run.count, run.failures);
    return run.failures == 0 ? 0 : 1;
}
