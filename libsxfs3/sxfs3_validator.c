/*
 * sxfs3_validator.c -- the C validator of SxFS v3 volumes (sxfs3_validator.h).
 *
 * It reads the whole image from memory and keeps a byte per block. The tests
 * hand it a copy; sxfs-cli check hands it a private mapping of the image file
 * (sxfs3_validate_in_place), so the journal replay never reaches the file and
 * only the blocks it reads are paged in.
 */
#define _GNU_SOURCE
#include "sxfs3_validator.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sxfs/sxfs3_format.h"

#define BS SXFS3_BLOCK_SIZE
#define BPG SXFS3_BLOCKS_PER_GROUP

static void die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "sxfs3-validator: ");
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

static int bit_test(const uint8_t* bitmap, uint32_t bit) {
    return (bitmap[bit / 8u] >> (bit % 8u)) & 1u;
}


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
    struct sxfs3_text tree;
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

static void text_add(struct sxfs3_text* text, const char* line) {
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

/* Paths are bounded by the 4096 bytes the VFS allows; the walker refuses
 * deeper ones rather than truncate them. */
#define VPATH_MAX 4096u

static void emit(struct vctx* c, const char* path, struct vinode* vi) {
    char line[VPATH_MAX + 256u];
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
        char child[VPATH_MAX];
        const size_t parent_length = strlen(path);
        if (parent_length + record->name_length + 2u > sizeof(child)) {
            return FAIL(c, "a path too deep for the walker");
        }
        memcpy(child, path, parent_length);
        size_t at = parent_length;
        if (strcmp(path, "/") != 0) {
            child[at++] = '/';
        }
        memcpy(child + at, name, record->name_length);
        child[at + record->name_length] = '\0';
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

/* Validates the image at `work`, replaying its journal into it, and appends
 * the report to `out`. `owned` says whether `work` is a copy to free. */
static void validate(uint8_t* work, int owned, uint64_t blocks, struct sxfs3_text* out, const char** why) {
    struct vctx context;
    struct vctx* c = &context;
    memset(c, 0, sizeof(*c));
    c->img = work;
    c->img_blocks = blocks;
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
    }
    if (why != NULL) {
        *why = c->why;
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
    if (owned) {
        free(c->img);
    }
}

void sxfs3_validate(const uint8_t* data, uint64_t blocks, struct sxfs3_text* out, const char** why) {
    uint8_t* copy = xcalloc(blocks, BS);
    memcpy(copy, data, blocks * BS);
    validate(copy, 1, blocks, out, why);
}

void sxfs3_validate_in_place(uint8_t* data, uint64_t blocks, struct sxfs3_text* out, const char** why) {
    validate(data, 0, blocks, out, why);
}

void sxfs3_text_add(struct sxfs3_text* text, const char* line) {
    text_add(text, line);
}

void sxfs3_text_free(struct sxfs3_text* text) {
    for (size_t i = 0; i < text->count; ++i) {
        free(text->lines[i]);
    }
    free(text->lines);
    memset(text, 0, sizeof(*text));
}
