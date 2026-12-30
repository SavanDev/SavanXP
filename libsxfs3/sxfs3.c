/*
 * sxfs3.c -- libsxfs3, the host writer and reader of SxFS v3 (sxfs3.h).
 *
 * The parts, in the order they appear:
 *
 *   cache      every metadata block read or written lives in a hash table of
 *              4 KiB buffers; data blocks bypass it. The superblock, the GDT
 *              and the bitmaps stay pinned; other clean blocks are dropped
 *              between operations when the table grows.
 *   undo       the first time an operation touches a block it saves a copy,
 *              so a failed operation restores the metadata it changed.
 *   journal    a transaction is the set of blocks touched since the last
 *              commit. Committing seals them (checksums, sequence), writes
 *              descriptors and payload, an ordering point, the commit block,
 *              another ordering point, then the blocks home. A checkpoint
 *              (an ordering point and the journal superblock) frees the ring
 *              and releases the blocks those transactions freed.
 *   allocator  per-group bitmaps, with the free count kept in the group
 *              descriptor and the superblock as bits change; a block freed by
 *              a transaction stays "held" until the checkpoint after it.
 *   inodes     chunks of 64 found through each group's chunk table.
 *   extents    a file's extent tree is read into a flat sorted list, changed
 *              there, and written back as a balanced tree, reusing its node
 *              blocks. Simple and always canonical; it costs a rewrite of the
 *              tree's nodes per change.
 *   dirs       leaves of variable records; an index of depth 0 or 1 once a
 *              directory needs a second block, split by hash.
 *
 * Freestanding C11 plus malloc, memcpy and qsort, so the kernel can compile
 * it (kernel/sxfs3/ stands in for the C library there). No locking.
 */
#include "sxfs3.h"

#include <stdlib.h>
#include <string.h>

#define BS SXFS3_BLOCK_SIZE
#define BPG SXFS3_BLOCKS_PER_GROUP
#define LEAF_START ((uint32_t)sizeof(struct sxfs3_block_header))
#define LEAF_ROOM (BS - LEAF_START)

/* Readers replay at most four descriptors per transaction (the validator in
 * tests/host keeps that many tags); a transaction never grows past it. */
#define TX_MAX_BLOCKS (4u * SXFS3_JOURNAL_DESC_TAGS)
/* A batch, or a multi-step operation, commits once it reaches this many. */
#define TX_SOFT_BLOCKS 512u
/* Data blocks one step of a write or fallocate handles. */
#define STEP_BLOCKS 2048u
/* Extents one step of a truncate releases. */
#define STEP_EXTENTS 256u
/* Clean blocks kept between operations, unless sxfs3_set_cache_budget says
 * otherwise. */
#define CACHE_BUDGET 16384u

#define TRY(expression)               \
    do {                              \
        const int try_rc_ = (expression); \
        if (try_rc_ < 0) {            \
            return try_rc_;           \
        }                             \
    } while (0)

/* ===================================================================== */
/* CRC32C, table-driven (same values as sxfs3_crc32c in the header)        */
/* ===================================================================== */

static uint32_t crc_table[8][256];
static int crc_ready;

static void crc_init(void) {
    if (crc_ready) {
        return;
    }
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
        }
        crc_table[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i) {
        for (int t = 1; t < 8; ++t) {
            crc_table[t][i] = (crc_table[t - 1][i] >> 8) ^ crc_table[0][crc_table[t - 1][i] & 0xFFu];
        }
    }
    crc_ready = 1;
}

static uint32_t crc(uint32_t seed, const void* data, size_t count) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t c = ~seed;
    while (count >= 8) {
        uint32_t low;
        uint32_t high;
        memcpy(&low, p, 4);
        memcpy(&high, p + 4, 4);
        low ^= c;
        c = crc_table[7][low & 0xFFu] ^ crc_table[6][(low >> 8) & 0xFFu] ^ crc_table[5][(low >> 16) & 0xFFu] ^
            crc_table[4][low >> 24] ^ crc_table[3][high & 0xFFu] ^ crc_table[2][(high >> 8) & 0xFFu] ^
            crc_table[1][(high >> 16) & 0xFFu] ^ crc_table[0][high >> 24];
        p += 8;
        count -= 8;
    }
    while (count-- > 0) {
        c = (c >> 8) ^ crc_table[0][(c ^ *p++) & 0xFFu];
    }
    return ~c;
}

static uint32_t crc_skip(uint32_t seed, const void* data, size_t count, size_t field) {
    static const uint8_t zero[4] = {0, 0, 0, 0};
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t c = crc(seed, bytes, field);
    c = crc(c, zero, 4);
    return crc(c, bytes + field + 4, count - field - 4);
}

static uint32_t block_checksum(uint32_t seed, const void* block) {
    return crc_skip(seed, block, BS, offsetof(struct sxfs3_block_header, checksum));
}

static uint32_t inode_checksum(uint32_t seed, const struct sxfs3_inode* inode) {
    return crc_skip(seed, inode, sizeof(*inode), offsetof(struct sxfs3_inode, checksum));
}

/* ===================================================================== */
/* The volume                                                             */
/* ===================================================================== */

enum entry_kind {
    K_RAW = 0,  /* written as is: a zeroed journal block at mkfs */
    K_SB,       /* block 0 */
    K_GDT,
    K_BITMAP,
    K_INODE,    /* a block of an inode chunk */
    K_META,     /* a block with an sxfs3_block_header */
};

struct entry {
    uint64_t block;
    uint8_t* data;
    struct entry* next;
    uint64_t op_gen; /* the operation that last saved an undo copy */
    uint32_t group;  /* a bitmap's group */
    uint8_t kind;
    uint8_t in_tx;
    uint8_t pinned;
    uint8_t verified; /* checked since it was read, or written by us */
};

struct undo {
    struct entry* entry;
    uint8_t* copy; /* NULL: the entry did not exist before this operation */
    uint8_t in_tx;
    uint8_t kind;
    uint8_t verified;
};

struct run {
    uint64_t start;
    uint64_t count;
};

struct runs {
    struct run* v;
    size_t count;
    size_t capacity;
};

struct sxfs3_volume {
    struct sxfs3_backend io;
    int writable;
    int direct; /* mkfs: commit writes home without the journal */
    int failed; /* a write failed: no further writes */
    uint32_t seed;

    struct entry** buckets;
    size_t bucket_count;
    size_t entry_count;
    struct entry* sb_entry;
    struct entry** gdt;     /* gdt_blocks entries, pinned */
    struct entry** bitmaps; /* per group, loaded on demand, pinned */
    uint8_t** hold;         /* per group: blocks freed, not yet checkpointed */
    uint32_t* hint;         /* per group: where the next search starts */

    struct entry** tx;
    size_t tx_count;
    size_t tx_capacity;
    struct runs tx_freed;   /* freed by the open transaction */
    struct runs ck_freed;   /* freed by committed, not checkpointed ones */
    size_t op_freed_mark;

    struct undo* undo;
    size_t undo_count;
    size_t undo_capacity;
    uint64_t op_gen;
    int op_depth;
    int batch;
    int first_fit;
    size_t cache_budget;
    int marking_clean; /* the transaction sxfs3_sync commits to set CLEAN */
    int (*held)(void* cookie, uint64_t ino);
    void* held_cookie;

    uint64_t next_sequence;
    uint32_t ring_head;
    uint32_t ring_used;
};

static struct sxfs3_superblock* SB(const struct sxfs3_volume* v) {
    return (struct sxfs3_superblock*)v->sb_entry->data;
}

static int64_t now(struct sxfs3_volume* v, uint32_t* ns) {
    *ns = 0;
    if (v->io.now == NULL) {
        return 0;
    }
    int64_t seconds = v->io.now(v->io.cookie, ns);
    if (*ns >= 1000000000u) {
        *ns = 0;
    }
    return seconds;
}

const char* sxfs3_strerror(int error) {
    switch (error) {
    case SXFS3_OK: return "ok";
    case SXFS3_ERR_IO: return "I/O error";
    case SXFS3_ERR_NO_SPACE: return "no space";
    case SXFS3_ERR_INVALID: return "invalid argument";
    case SXFS3_ERR_EXISTS: return "already exists";
    case SXFS3_ERR_NOT_FOUND: return "not found";
    case SXFS3_ERR_NOT_DIR: return "not a directory";
    case SXFS3_ERR_IS_DIR: return "is a directory";
    case SXFS3_ERR_NOT_EMPTY: return "directory not empty";
    case SXFS3_ERR_TOO_LONG: return "name too long";
    case SXFS3_ERR_CORRUPT: return "corrupt metadata";
    case SXFS3_ERR_READ_ONLY: return "read-only";
    case SXFS3_ERR_REFUSED: return "not a mountable SxFS v3 volume";
    case SXFS3_ERR_NO_MEMORY: return "out of memory";
    default: return "unknown error";
    }
}

static int runs_push(struct runs* runs, uint64_t start, uint64_t count) {
    if (runs->count == runs->capacity) {
        const size_t capacity = runs->capacity == 0 ? 64 : runs->capacity * 2;
        struct run* grown = realloc(runs->v, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        runs->v = grown;
        runs->capacity = capacity;
    }
    runs->v[runs->count++] = (struct run){start, count};
    return SXFS3_OK;
}

/* ---- backend ---- */

static int io_read(struct sxfs3_volume* v, uint64_t block, uint32_t count, void* buffer) {
    return v->io.read(v->io.cookie, block, count, buffer) == 0 ? SXFS3_OK : SXFS3_ERR_IO;
}

static int io_write(struct sxfs3_volume* v, uint64_t block, uint32_t count, const void* buffer) {
    if (v->failed) {
        return SXFS3_ERR_IO;
    }
    if (v->io.write(v->io.cookie, block, count, buffer) != 0) {
        v->failed = 1;
        return SXFS3_ERR_IO;
    }
    return SXFS3_OK;
}

static int io_flush(struct sxfs3_volume* v) {
    if (v->failed) {
        return SXFS3_ERR_IO;
    }
    if (v->io.flush != NULL && v->io.flush(v->io.cookie) != 0) {
        v->failed = 1;
        return SXFS3_ERR_IO;
    }
    return SXFS3_OK;
}

/* ===================================================================== */
/* Cache                                                                  */
/* ===================================================================== */

static size_t bucket_of(const struct sxfs3_volume* v, uint64_t block) {
    return (size_t)((block * 0x9E3779B97F4A7C15ull) >> 20) & (v->bucket_count - 1u);
}

static struct entry* cache_find(const struct sxfs3_volume* v, uint64_t block) {
    for (struct entry* e = v->buckets[bucket_of(v, block)]; e != NULL; e = e->next) {
        if (e->block == block) {
            return e;
        }
    }
    return NULL;
}

static int cache_grow(struct sxfs3_volume* v) {
    const size_t count = v->bucket_count * 2u;
    struct entry** buckets = calloc(count, sizeof(*buckets));
    if (buckets == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    struct entry** old = v->buckets;
    const size_t old_count = v->bucket_count;
    v->buckets = buckets;
    v->bucket_count = count;
    for (size_t i = 0; i < old_count; ++i) {
        for (struct entry* e = old[i]; e != NULL;) {
            struct entry* next = e->next;
            const size_t b = bucket_of(v, e->block);
            e->next = buckets[b];
            buckets[b] = e;
            e = next;
        }
    }
    free(old);
    return SXFS3_OK;
}

static int cache_insert(struct sxfs3_volume* v, uint64_t block, struct entry** out) {
    if (v->entry_count >= v->bucket_count) {
        TRY(cache_grow(v));
    }
    struct entry* e = calloc(1, sizeof(*e));
    if (e == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    e->data = malloc(BS);
    if (e->data == NULL) {
        free(e);
        return SXFS3_ERR_NO_MEMORY;
    }
    e->block = block;
    const size_t b = bucket_of(v, block);
    e->next = v->buckets[b];
    v->buckets[b] = e;
    ++v->entry_count;
    *out = e;
    return SXFS3_OK;
}

static void cache_remove(struct sxfs3_volume* v, struct entry* target) {
    struct entry** link = &v->buckets[bucket_of(v, target->block)];
    while (*link != NULL && *link != target) {
        link = &(*link)->next;
    }
    if (*link == target) {
        *link = target->next;
        --v->entry_count;
    }
    free(target->data);
    free(target);
}

/* Drops clean, unpinned blocks once the table is past its budget. Only
 * between operations: inside one, callers hold pointers into the cache. */
static void cache_trim(struct sxfs3_volume* v) {
    if (v->entry_count <= v->cache_budget || v->op_depth > 0) {
        return;
    }
    for (size_t i = 0; i < v->bucket_count; ++i) {
        struct entry** link = &v->buckets[i];
        while (*link != NULL) {
            struct entry* e = *link;
            if (!e->pinned && !e->in_tx) {
                *link = e->next;
                --v->entry_count;
                free(e->data);
                free(e);
            } else {
                link = &e->next;
            }
        }
    }
}

/* The cached copy of `block`, read on a miss. */
static int load(struct sxfs3_volume* v, uint64_t block, struct entry** out) {
    if (v->sb_entry != NULL && block != 0 && block >= SB(v)->total_blocks) {
        return SXFS3_ERR_CORRUPT;
    }
    struct entry* e = cache_find(v, block);
    if (e == NULL) {
        TRY(cache_insert(v, block, &e));
        const int rc = io_read(v, block, 1, e->data);
        if (rc < 0) {
            cache_remove(v, e);
            return rc;
        }
    }
    *out = e;
    return SXFS3_OK;
}

/* A headered metadata block of `kind` that `owner` reaches, checked the first
 * time it is used after being read. */
static int load_meta(struct sxfs3_volume* v, uint64_t block, uint32_t kind, uint64_t owner, struct entry** out) {
    if (block == 0 || block >= SB(v)->total_blocks) {
        return SXFS3_ERR_CORRUPT;
    }
    struct entry* e;
    TRY(load(v, block, &e));
    if (!e->verified) {
        const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)e->data;
        if (header->magic != kind || header->block != block || header->owner != owner ||
            header->checksum != block_checksum(v->seed, e->data)) {
            return SXFS3_ERR_CORRUPT;
        }
        e->verified = 1;
        e->kind = K_META;
    } else {
        const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)e->data;
        if (header->magic != kind || header->owner != owner) {
            return SXFS3_ERR_CORRUPT;
        }
    }
    *out = e;
    return SXFS3_OK;
}

/* ===================================================================== */
/* Undo and transactions                                                  */
/* ===================================================================== */

static int tx_add(struct sxfs3_volume* v, struct entry* e) {
    if (e->in_tx) {
        return SXFS3_OK;
    }
    if (v->tx_count == v->tx_capacity) {
        const size_t capacity = v->tx_capacity == 0 ? 256 : v->tx_capacity * 2;
        struct entry** grown = realloc(v->tx, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        v->tx = grown;
        v->tx_capacity = capacity;
    }
    v->tx[v->tx_count++] = e;
    e->in_tx = 1;
    return SXFS3_OK;
}

static int save_undo(struct sxfs3_volume* v, struct entry* e, int created) {
    if (e->op_gen == v->op_gen) {
        return SXFS3_OK;
    }
    if (v->undo_count == v->undo_capacity) {
        const size_t capacity = v->undo_capacity == 0 ? 64 : v->undo_capacity * 2;
        struct undo* grown = realloc(v->undo, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        v->undo = grown;
        v->undo_capacity = capacity;
    }
    struct undo* u = &v->undo[v->undo_count];
    u->entry = e;
    u->copy = NULL;
    u->in_tx = e->in_tx;
    u->kind = e->kind;
    u->verified = e->verified;
    if (!created) {
        u->copy = malloc(BS);
        if (u->copy == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        memcpy(u->copy, e->data, BS);
    }
    ++v->undo_count;
    e->op_gen = v->op_gen;
    return SXFS3_OK;
}

/* Every change to a cached block is preceded by this: it saves the undo copy
 * and puts the block in the open transaction. */
static int touch(struct sxfs3_volume* v, struct entry* e, uint8_t kind) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    TRY(save_undo(v, e, 0));
    TRY(tx_add(v, e));
    e->kind = kind;
    e->verified = 1;
    return SXFS3_OK;
}

/* A newly allocated metadata block: zeroed, not read. */
static int fresh(struct sxfs3_volume* v, uint64_t block, uint8_t kind, struct entry** out) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    struct entry* e = cache_find(v, block);
    if (e != NULL) {
        TRY(save_undo(v, e, 0));
    } else {
        TRY(cache_insert(v, block, &e));
        const int rc = save_undo(v, e, 1);
        if (rc < 0) {
            cache_remove(v, e);
            return rc;
        }
    }
    TRY(tx_add(v, e));
    memset(e->data, 0, BS);
    e->kind = kind;
    e->verified = 1;
    *out = e;
    return SXFS3_OK;
}

static void undo_drop(struct sxfs3_volume* v) {
    for (size_t i = 0; i < v->undo_count; ++i) {
        free(v->undo[i].copy);
    }
    v->undo_count = 0;
    ++v->op_gen;
}

static void hold_clear(struct sxfs3_volume* v, const struct run* r) {
    for (uint64_t b = r->start; b < r->start + r->count; ++b) {
        uint8_t* hold = v->hold[b / BPG];
        if (hold != NULL) {
            const uint32_t bit = (uint32_t)(b % BPG);
            hold[bit / 8u] &= (uint8_t) ~(1u << (bit % 8u));
        }
    }
}

/* Restores every block the operation touched and forgets the blocks it
 * freed. */
static void op_abort(struct sxfs3_volume* v) {
    for (size_t i = v->undo_count; i-- > 0;) {
        struct undo* u = &v->undo[i];
        struct entry* e = u->entry;
        if (u->copy != NULL) {
            memcpy(e->data, u->copy, BS);
            e->in_tx = u->in_tx;
            e->kind = u->kind;
            e->verified = u->verified;
        } else {
            e->in_tx = 0;
            e->pinned = 0;
        }
    }
    size_t kept = 0;
    for (size_t i = 0; i < v->tx_count; ++i) {
        if (v->tx[i]->in_tx) {
            v->tx[kept++] = v->tx[i];
        }
    }
    v->tx_count = kept;
    for (size_t i = v->undo_count; i-- > 0;) {
        if (v->undo[i].copy == NULL) {
            cache_remove(v, v->undo[i].entry);
        }
    }
    for (size_t i = v->op_freed_mark; i < v->tx_freed.count; ++i) {
        hold_clear(v, &v->tx_freed.v[i]);
    }
    v->tx_freed.count = v->op_freed_mark;
    undo_drop(v);
}

/* ---- sealing ---- */

static struct sxfs3_group_desc* GD(const struct sxfs3_volume* v, uint32_t group) {
    return (struct sxfs3_group_desc*)(v->gdt[group / SXFS3_GROUP_DESCS_PER_BLOCK]->data +
                                      (group % SXFS3_GROUP_DESCS_PER_BLOCK) * SXFS3_GROUP_DESC_SIZE);
}

static int bit_get(const uint8_t* bitmap, uint32_t bit) {
    return (bitmap[bit / 8u] >> (bit % 8u)) & 1u;
}

static void bit_put(uint8_t* bitmap, uint32_t bit, int value) {
    if (value) {
        bitmap[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
    } else {
        bitmap[bit / 8u] &= (uint8_t) ~(1u << (bit % 8u));
    }
}

/* Recomputes what the descriptor says about its bitmap. */
static void seal_bitmap(struct sxfs3_volume* v, struct entry* e) {
    const uint32_t group = e->group;
    struct sxfs3_group_desc* gd = GD(v, group);
    const uint32_t blocks = sxfs3_group_blocks(SB(v)->total_blocks, group);
    uint32_t free_blocks = 0;
    uint32_t run = 0;
    uint32_t largest = 0;
    for (uint32_t i = 0; i < blocks; ++i) {
        if (bit_get(e->data, i)) {
            run = 0;
        } else {
            ++free_blocks;
            if (++run > largest) {
                largest = run;
            }
        }
    }
    gd->free_blocks = free_blocks;
    gd->largest_free_run = largest;
    gd->bitmap_checksum = crc(v->seed, e->data, BS);
}

static int seal(struct sxfs3_volume* v, uint64_t sequence) {
    for (size_t i = 0; i < v->tx_count; ++i) {
        if (v->tx[i]->kind == K_BITMAP) {
            seal_bitmap(v, v->tx[i]);
            TRY(tx_add(v, v->gdt[v->tx[i]->group / SXFS3_GROUP_DESCS_PER_BLOCK]));
            v->gdt[v->tx[i]->group / SXFS3_GROUP_DESCS_PER_BLOCK]->kind = K_GDT;
        }
    }
    const struct sxfs3_superblock* sb = SB(v);
    for (size_t i = 0; i < v->tx_count; ++i) {
        struct entry* e = v->tx[i];
        switch (e->kind) {
        case K_GDT: {
            const uint32_t first = (uint32_t)(e->block - sb->gdt_block) * SXFS3_GROUP_DESCS_PER_BLOCK;
            for (uint32_t k = 0; k < SXFS3_GROUP_DESCS_PER_BLOCK && first + k < sb->group_count; ++k) {
                struct sxfs3_group_desc* gd =
                    (struct sxfs3_group_desc*)(e->data + k * SXFS3_GROUP_DESC_SIZE);
                const uint32_t group = first + k;
                const uint8_t index[4] = {(uint8_t)group, (uint8_t)(group >> 8), (uint8_t)(group >> 16),
                                          (uint8_t)(group >> 24)};
                gd->checksum = crc_skip(crc(v->seed, index, 4), gd, sizeof(*gd),
                                        offsetof(struct sxfs3_group_desc, checksum));
            }
            break;
        }
        case K_INODE:
            for (uint32_t k = 0; k < SXFS3_INODES_PER_BLOCK; ++k) {
                struct sxfs3_inode* inode = (struct sxfs3_inode*)(e->data + k * SXFS3_INODE_SIZE);
                if (inode->mode != 0) {
                    inode->checksum = inode_checksum(v->seed, inode);
                }
            }
            break;
        case K_META: {
            struct sxfs3_block_header* header = (struct sxfs3_block_header*)e->data;
            header->sequence = sequence;
            header->checksum = block_checksum(v->seed, e->data);
            break;
        }
        default:
            break;
        }
    }
    struct sxfs3_superblock* live = SB(v);
    live->checksum = crc_skip(0, live, sizeof(*live), offsetof(struct sxfs3_superblock, checksum));
    return SXFS3_OK;
}

static void finish_tx(struct sxfs3_volume* v) {
    for (size_t i = 0; i < v->tx_count; ++i) {
        v->tx[i]->in_tx = 0;
    }
    v->tx_count = 0;
    for (size_t i = 0; i < v->tx_freed.count; ++i) {
        runs_push(&v->ck_freed, v->tx_freed.v[i].start, v->tx_freed.v[i].count);
    }
    v->tx_freed.count = 0;
    v->op_freed_mark = 0;
    undo_drop(v);
}

static uint32_t ring_next(const struct sxfs3_volume* v, uint32_t position) {
    return position + 1u == SB(v)->journal_blocks ? 1u : position + 1u;
}

static int write_journal_superblock(struct sxfs3_volume* v) {
    const struct sxfs3_superblock* sb = SB(v);
    uint8_t* block = calloc(1, BS);
    if (block == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    struct sxfs3_journal_superblock* js = (struct sxfs3_journal_superblock*)block;
    js->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_SB, 0, sb->journal_block, v->next_sequence - 1u, 0};
    js->first_sequence = v->next_sequence;
    js->first_block = v->ring_head;
    js->blocks = sb->journal_blocks;
    js->header.checksum = block_checksum(v->seed, block);
    int rc = io_write(v, sb->journal_block, 1, block);
    free(block);
    return rc;
}

/* Everything committed is home: say so in the journal superblock and let the
 * blocks those transactions freed be allocated again. */
static int checkpoint(struct sxfs3_volume* v) {
    if (v->ring_used == 0 && v->ck_freed.count == 0) {
        return SXFS3_OK;
    }
    TRY(io_flush(v));
    TRY(write_journal_superblock(v));
    TRY(io_flush(v));
    v->ring_used = 0;
    for (size_t i = 0; i < v->ck_freed.count; ++i) {
        hold_clear(v, &v->ck_freed.v[i]);
    }
    v->ck_freed.count = 0;
    return SXFS3_OK;
}

static int commit_direct(struct sxfs3_volume* v) {
    TRY(seal(v, SB(v)->sequence));
    for (size_t i = 0; i < v->tx_count; ++i) {
        if (v->tx[i] != v->sb_entry) {
            TRY(io_write(v, v->tx[i]->block, 1, v->tx[i]->data));
        }
    }
    finish_tx(v);
    return SXFS3_OK;
}

/* Commits the open transaction, in the order of "Commit order". */
static int commit(struct sxfs3_volume* v) {
    if (v->tx_count == 0) {
        return SXFS3_OK;
    }
    if (v->failed) {
        return SXFS3_ERR_IO;
    }
    if (v->direct) {
        return commit_direct(v);
    }
    struct sxfs3_superblock* sb = SB(v);
    const uint64_t sequence = v->next_sequence;
    TRY(save_undo(v, v->sb_entry, 0));
    TRY(tx_add(v, v->sb_entry));
    v->sb_entry->kind = K_SB;
    uint32_t ns;
    sb->sequence = sequence;
    sb->last_write = (uint64_t)now(v, &ns);
    /* A change after sxfs3_sync marked the volume clean makes it dirty again
     * in the same transaction. */
    if (!v->marking_clean) {
        sb->flags &= ~SXFS3_FLAG_CLEAN;
    }
    TRY(seal(v, sequence));

    const size_t count = v->tx_count;
    const size_t descriptors = (count + SXFS3_JOURNAL_DESC_TAGS - 1u) / SXFS3_JOURNAL_DESC_TAGS;
    const size_t need = count + descriptors + 1u;
    if (count > TX_MAX_BLOCKS || need > sb->journal_blocks - 1u) {
        return SXFS3_ERR_NO_SPACE;
    }
    if (sb->journal_blocks - 1u - v->ring_used < need) {
        TRY(checkpoint(v));
    }

    uint8_t* scratch = calloc(1, BS);
    if (scratch == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    int rc = SXFS3_OK;
    uint32_t position = v->ring_head;
    uint32_t sum = v->seed;
    for (size_t first = 0; first < count && rc == SXFS3_OK; first += SXFS3_JOURNAL_DESC_TAGS) {
        const size_t tags = count - first < SXFS3_JOURNAL_DESC_TAGS ? count - first : SXFS3_JOURNAL_DESC_TAGS;
        memset(scratch, 0, BS);
        struct sxfs3_journal_descriptor* d = (struct sxfs3_journal_descriptor*)scratch;
        d->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_DESC, 0, sb->journal_block + position, sequence, 0};
        d->count = (uint32_t)tags;
        for (size_t i = 0; i < tags; ++i) {
            d->tags[i] = v->tx[first + i]->block;
        }
        d->header.checksum = block_checksum(v->seed, scratch);
        rc = io_write(v, sb->journal_block + position, 1, scratch);
        sum = crc(sum, scratch, BS);
        position = ring_next(v, position);
        for (size_t i = 0; i < tags && rc == SXFS3_OK; ++i) {
            rc = io_write(v, sb->journal_block + position, 1, v->tx[first + i]->data);
            sum = crc(sum, v->tx[first + i]->data, BS);
            position = ring_next(v, position);
        }
    }
    if (rc == SXFS3_OK) {
        rc = io_flush(v);
    }
    if (rc == SXFS3_OK) {
        memset(scratch, 0, BS);
        struct sxfs3_journal_commit* c = (struct sxfs3_journal_commit*)scratch;
        c->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_COMMIT, 0, sb->journal_block + position, sequence, 0};
        c->sequence = sequence;
        c->time = sb->last_write;
        c->checksum = sum;
        c->header.checksum = block_checksum(v->seed, scratch);
        rc = io_write(v, sb->journal_block + position, 1, scratch);
        position = ring_next(v, position);
    }
    free(scratch);
    if (rc == SXFS3_OK) {
        rc = io_flush(v);
    }
    for (size_t i = 0; i < count && rc == SXFS3_OK; ++i) {
        rc = io_write(v, v->tx[i]->block, 1, v->tx[i]->data);
    }
    if (rc < 0) {
        v->failed = 1;
        return rc;
    }
    v->ring_head = position;
    v->ring_used += (uint32_t)need;
    ++v->next_sequence;
    finish_tx(v);
    return SXFS3_OK;
}

/* ---- operations ---- */

/* Whether the open transaction, with the superblock every commit adds,
 * fits one commit. */
static int tx_fits(const struct sxfs3_volume* v) {
    const size_t count = v->tx_count + (v->sb_entry->in_tx ? 0u : 1u);
    const size_t need = count + (count + SXFS3_JOURNAL_DESC_TAGS - 1u) / SXFS3_JOURNAL_DESC_TAGS + 1u;
    return count <= TX_MAX_BLOCKS && need <= SB(v)->journal_blocks - 1u;
}

/* The size at which a batch or a multi-step operation commits: a quarter of
 * the journal, at most TX_SOFT_BLOCKS. */
static size_t tx_soft(const struct sxfs3_volume* v) {
    const size_t quarter = (SB(v)->journal_blocks - 1u) / 4u;
    return quarter < TX_SOFT_BLOCKS ? quarter : TX_SOFT_BLOCKS;
}

static void op_begin(struct sxfs3_volume* v) {
    if (v->op_depth++ == 0) {
        undo_drop(v);
        v->op_freed_mark = v->tx_freed.count;
    }
}

static int op_end(struct sxfs3_volume* v, int rc) {
    if (--v->op_depth > 0) {
        return rc;
    }
    if (rc >= 0 && !tx_fits(v)) {
        rc = SXFS3_ERR_NO_SPACE; /* an operation larger than the journal */
    }
    if (rc < 0) {
        op_abort(v);
    } else {
        undo_drop(v);
        v->op_freed_mark = v->tx_freed.count;
        if (!v->batch || v->tx_count >= tx_soft(v)) {
            rc = commit(v);
        }
    }
    cache_trim(v);
    return rc;
}

/* A point inside a multi-step operation where the metadata is consistent:
 * commit there if the transaction has grown, so no step outgrows the
 * journal. What was done before it is no longer undone. */
static int step(struct sxfs3_volume* v, int force) {
    if (v->tx_count == 0 || (!force && v->tx_count < tx_soft(v))) {
        return SXFS3_OK;
    }
    if (!tx_fits(v)) {
        return SXFS3_ERR_NO_SPACE;
    }
    undo_drop(v);
    TRY(commit(v));
    v->op_freed_mark = v->tx_freed.count;
    return SXFS3_OK;
}

/* ===================================================================== */
/* Allocator                                                              */
/* ===================================================================== */

static int touch_sb(struct sxfs3_volume* v) {
    return touch(v, v->sb_entry, K_SB);
}

static int touch_gd(struct sxfs3_volume* v, uint32_t group) {
    return touch(v, v->gdt[group / SXFS3_GROUP_DESCS_PER_BLOCK], K_GDT);
}

static int group_bitmap(struct sxfs3_volume* v, uint32_t group, struct entry** out) {
    if (v->bitmaps[group] == NULL) {
        struct entry* e;
        TRY(load(v, GD(v, group)->block_bitmap, &e));
        e->pinned = 1;
        e->kind = K_BITMAP;
        e->group = group;
        v->bitmaps[group] = e;
    }
    *out = v->bitmaps[group];
    return SXFS3_OK;
}

static int held(const struct sxfs3_volume* v, uint32_t group, uint32_t bit) {
    return v->hold[group] != NULL && bit_get(v->hold[group], bit);
}

static int mark_range(struct sxfs3_volume* v, uint32_t group, uint32_t first, uint32_t count) {
    struct entry* bitmap;
    TRY(group_bitmap(v, group, &bitmap));
    TRY(touch(v, bitmap, K_BITMAP));
    TRY(touch_gd(v, group));
    TRY(touch_sb(v));
    for (uint32_t i = 0; i < count; ++i) {
        bit_put(bitmap->data, first + i, 1);
    }
    GD(v, group)->free_blocks -= count;
    SB(v)->free_blocks -= count;
    return SXFS3_OK;
}

/* A run of up to `want` free blocks in `group`, at least `min`, starting on
 * a multiple of `align`. */
static int alloc_in_group(struct sxfs3_volume* v, uint32_t group, uint32_t want, uint32_t align, uint32_t min,
                          uint64_t* start, uint32_t* got) {
    struct entry* bitmap;
    TRY(group_bitmap(v, group, &bitmap));
    const uint32_t blocks = sxfs3_group_blocks(SB(v)->total_blocks, group);
    const uint8_t* bits = bitmap->data;
    uint32_t from = v->first_fit ? 0 : v->hint[group] % blocks;
    for (int pass = 0; pass < 2; ++pass) {
        const uint32_t limit = pass == 0 ? blocks : from;
        uint32_t i = pass == 0 ? from : 0;
        if (align > 1) {
            i = (i + align - 1u) / align * align;
        }
        while (i < limit) {
            if ((bits[i / 8u] == 0xFF && i % 8u == 0) || bit_get(bits, i) || held(v, group, i)) {
                i += (bits[i / 8u] == 0xFF && i % 8u == 0) ? 8u : 1u;
                if (align > 1) {
                    i = (i + align - 1u) / align * align;
                }
                continue;
            }
            uint32_t n = 0;
            while (n < want && i + n < blocks && !bit_get(bits, i + n) && !held(v, group, i + n)) {
                ++n;
            }
            if (n >= min) {
                TRY(mark_range(v, group, i, n));
                v->hint[group] = i + n;
                *start = (uint64_t)group * BPG + i;
                *got = n;
                return SXFS3_OK;
            }
            i += n + 1u;
            if (align > 1) {
                i = (i + align - 1u) / align * align;
            }
        }
    }
    return SXFS3_ERR_NO_SPACE;
}

static int alloc_blocks(struct sxfs3_volume* v, uint32_t goal, uint32_t want, uint32_t align, uint32_t min,
                        uint64_t* start, uint32_t* got) {
    const uint32_t groups = SB(v)->group_count;
    goal %= groups;
    for (uint32_t k = 0; k < groups; ++k) {
        const uint32_t group = (goal + k) % groups;
        if (GD(v, group)->free_blocks < min) {
            continue;
        }
        const int rc = alloc_in_group(v, group, want, align, min, start, got);
        if (rc != SXFS3_ERR_NO_SPACE) {
            return rc;
        }
    }
    return SXFS3_ERR_NO_SPACE;
}

/* Clears the blocks in their bitmaps and holds them until a checkpoint. */
static int free_blocks(struct sxfs3_volume* v, uint64_t start, uint64_t count) {
    const struct sxfs3_superblock* sb = SB(v);
    if (start == 0 || start >= sb->total_blocks || count > sb->total_blocks - start) {
        return SXFS3_ERR_CORRUPT;
    }
    while (count > 0) {
        const uint32_t group = (uint32_t)(start / BPG);
        const uint32_t first = (uint32_t)(start % BPG);
        const uint32_t n = (uint32_t)(count < BPG - first ? count : BPG - first);
        struct entry* bitmap;
        TRY(group_bitmap(v, group, &bitmap));
        for (uint32_t i = 0; i < n; ++i) {
            if (!bit_get(bitmap->data, first + i)) {
                return SXFS3_ERR_CORRUPT;
            }
        }
        if (v->hold[group] == NULL) {
            v->hold[group] = calloc(1, BS);
            if (v->hold[group] == NULL) {
                return SXFS3_ERR_NO_MEMORY;
            }
        }
        TRY(runs_push(&v->tx_freed, start, n));
        TRY(touch(v, bitmap, K_BITMAP));
        TRY(touch_gd(v, group));
        TRY(touch_sb(v));
        for (uint32_t i = 0; i < n; ++i) {
            bit_put(bitmap->data, first + i, 0);
            bit_put(v->hold[group], first + i, 1);
            struct entry* cached = cache_find(v, start + i);
            if (cached != NULL && !cached->in_tx && !cached->pinned && cached->op_gen != v->op_gen) {
                cache_remove(v, cached);
            }
        }
        GD(v, group)->free_blocks += n;
        SB(v)->free_blocks += n;
        start += n;
        count -= n;
    }
    return SXFS3_OK;
}

/* ===================================================================== */
/* Inodes                                                                 */
/* ===================================================================== */

static uint32_t ino_group(uint64_t ino) {
    return (uint32_t)(sxfs3_ino_chunk(ino) / BPG);
}

static struct sxfs3_inode* REC(struct entry* e, uint64_t ino) {
    return (struct sxfs3_inode*)(e->data + sxfs3_ino_offset(ino));
}

/* sxfs3_inode_valid without its checksum, which inode_checksum computes
 * faster. */
static int inode_fields_valid(const struct sxfs3_inode* inode, uint64_t ino) {
    if (inode->ino != ino) {
        return 0;
    }
    const uint32_t type = sxfs3_mode_type(inode->mode);
    if (sxfs3_dirent_type_of(inode->mode) == 0 || (inode->flags & ~SXFS3_KNOWN_INODE_FLAGS) != 0) {
        return 0;
    }
    if (inode->mtime_ns >= 1000000000u || inode->ctime_ns >= 1000000000u || inode->atime_ns >= 1000000000u ||
        inode->btime_ns >= 1000000000u) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(inode->reserved); ++i) {
        if (inode->reserved[i] != 0) {
            return 0;
        }
    }
    const int inline_data = (inode->flags & SXFS3_INODE_INLINE) != 0;
    if (type == SXFS3_MODE_DIRECTORY) {
        return !inline_data && inode->size % SXFS3_BLOCK_SIZE == 0 && inode->link_count <= 1u;
    }
    if ((inode->flags & SXFS3_INODE_INDEXED) != 0) {
        return 0;
    }
    if (type == SXFS3_MODE_SYMLINK && (inode->size == 0 || inode->size > SXFS3_MAX_SYMLINK_TARGET)) {
        return 0;
    }
    if (inline_data) {
        if (inode->size > SXFS3_INLINE_CAPACITY) {
            return 0;
        }
        for (uint64_t i = inode->size; i < SXFS3_INLINE_CAPACITY; ++i) {
            if (inode->data[i] != 0) {
                return 0;
            }
        }
    }
    return 1;
}

/* An allocated inode, checked while its block is clean. */
static int inode_load(struct sxfs3_volume* v, uint64_t ino, struct entry** out, struct sxfs3_inode** rec) {
    if (ino == 0 || sxfs3_ino_block(ino) >= SB(v)->total_blocks) {
        return SXFS3_ERR_CORRUPT;
    }
    struct entry* e;
    TRY(load(v, sxfs3_ino_block(ino), &e));
    struct sxfs3_inode* r = REC(e, ino);
    if (r->mode == 0) {
        return SXFS3_ERR_CORRUPT;
    }
    if (!e->in_tx) {
        if (r->checksum != inode_checksum(v->seed, r) || !inode_fields_valid(r, ino)) {
            return SXFS3_ERR_CORRUPT;
        }
    }
    e->kind = K_INODE;
    *out = e;
    *rec = r;
    return SXFS3_OK;
}

static int touch_inode(struct sxfs3_volume* v, struct entry* e) {
    return touch(v, e, K_INODE);
}

static void stamp(struct sxfs3_volume* v, struct sxfs3_inode* rec, int contents) {
    uint32_t ns;
    const int64_t t = now(v, &ns);
    rec->ctime = t;
    rec->ctime_ns = ns;
    if (contents) {
        rec->mtime = t;
        rec->mtime_ns = ns;
    }
}

static int chunk_table_add(struct sxfs3_volume* v, uint32_t group, uint64_t chunk) {
    struct sxfs3_group_desc* gd = GD(v, group);
    struct entry* last = NULL;
    for (uint64_t table = gd->chunk_table, guard = 0; table != 0; ++guard) {
        if (guard > SB(v)->total_blocks) {
            return SXFS3_ERR_CORRUPT;
        }
        TRY(load_meta(v, table, SXFS3_KIND_CHUNK_TABLE, 0, &last));
        table = ((struct sxfs3_chunk_table*)last->data)->next;
    }
    if (last == NULL || ((struct sxfs3_chunk_table*)last->data)->count == SXFS3_CHUNK_TABLE_ENTRIES) {
        uint64_t block;
        uint32_t got;
        TRY(alloc_in_group(v, group, 1, 1, 1, &block, &got));
        struct entry* e;
        TRY(fresh(v, block, K_META, &e));
        struct sxfs3_chunk_table* ct = (struct sxfs3_chunk_table*)e->data;
        ct->header = (struct sxfs3_block_header){SXFS3_KIND_CHUNK_TABLE, 0, block, 0, 0};
        if (last == NULL) {
            TRY(touch_gd(v, group));
            gd->chunk_table = block;
        } else {
            TRY(touch(v, last, K_META));
            ((struct sxfs3_chunk_table*)last->data)->next = block;
        }
        last = e;
    }
    TRY(touch(v, last, K_META));
    struct sxfs3_chunk_table* ct = (struct sxfs3_chunk_table*)last->data;
    ct->entries[ct->count++] = (struct sxfs3_chunk_entry){(uint32_t)(chunk - (uint64_t)group * BPG), 0, ~0ull};
    TRY(touch_gd(v, group));
    gd->chunk_count += 1;
    gd->free_inodes += SXFS3_CHUNK_INODES;
    return SXFS3_OK;
}

/* Takes a free slot from `group`'s chunks; *ino stays 0 if it has none. */
static int take_slot(struct sxfs3_volume* v, uint32_t group, uint64_t* ino) {
    *ino = 0;
    struct sxfs3_group_desc* gd = GD(v, group);
    if (gd->free_inodes == 0) {
        return SXFS3_OK;
    }
    for (uint64_t table = gd->chunk_table, guard = 0; table != 0; ++guard) {
        if (guard > SB(v)->total_blocks) {
            return SXFS3_ERR_CORRUPT;
        }
        struct entry* e;
        TRY(load_meta(v, table, SXFS3_KIND_CHUNK_TABLE, 0, &e));
        struct sxfs3_chunk_table* ct = (struct sxfs3_chunk_table*)e->data;
        if (ct->count > SXFS3_CHUNK_TABLE_ENTRIES) {
            return SXFS3_ERR_CORRUPT;
        }
        for (uint32_t i = 0; i < ct->count; ++i) {
            if (ct->entries[i].free_mask != 0) {
                const uint32_t slot = (uint32_t)__builtin_ctzll(ct->entries[i].free_mask);
                TRY(touch(v, e, K_META));
                ct->entries[i].free_mask &= ~(1ull << slot);
                TRY(touch_gd(v, group));
                gd->free_inodes -= 1;
                *ino = sxfs3_ino_of((uint64_t)group * BPG + ct->entries[i].first_block, slot);
                return SXFS3_OK;
            }
        }
        table = ct->next;
    }
    return SXFS3_ERR_CORRUPT; /* free_inodes says there is one */
}

static int inode_alloc(struct sxfs3_volume* v, uint32_t goal, uint16_t mode, uint32_t uid, uint32_t gid,
                       uint64_t* out, struct entry** out_entry, struct sxfs3_inode** out_rec) {
    const uint32_t groups = SB(v)->group_count;
    goal %= groups;
    uint64_t ino = 0;
    for (uint32_t k = 0; k < groups && ino == 0; ++k) {
        TRY(take_slot(v, (goal + k) % groups, &ino));
    }
    if (ino == 0) {
        uint64_t chunk = 0;
        uint32_t got;
        uint32_t group = goal;
        int rc = SXFS3_ERR_NO_SPACE;
        for (uint32_t k = 0; k < groups && rc == SXFS3_ERR_NO_SPACE; ++k) {
            group = (goal + k) % groups;
            if (GD(v, group)->free_blocks >= SXFS3_CHUNK_BLOCKS) {
                rc = alloc_in_group(v, group, SXFS3_CHUNK_BLOCKS, SXFS3_CHUNK_BLOCKS, SXFS3_CHUNK_BLOCKS, &chunk,
                                    &got);
            }
        }
        TRY(rc);
        for (uint32_t i = 0; i < SXFS3_CHUNK_BLOCKS; ++i) {
            struct entry* e;
            TRY(fresh(v, chunk + i, K_INODE, &e));
        }
        TRY(chunk_table_add(v, group, chunk));
        TRY(take_slot(v, group, &ino));
        if (ino == 0) {
            return SXFS3_ERR_CORRUPT;
        }
    }
    struct entry* e;
    TRY(load(v, sxfs3_ino_block(ino), &e));
    struct sxfs3_inode* rec = REC(e, ino);
    if (!sxfs3_inode_is_free(rec)) {
        return SXFS3_ERR_CORRUPT;
    }
    TRY(touch_inode(v, e));
    const uint32_t generation = rec->generation + 1u;
    memset(rec, 0, sizeof(*rec));
    rec->ino = ino;
    rec->mode = mode;
    rec->generation = generation;
    rec->link_count = 1;
    rec->uid = uid;
    rec->gid = gid;
    uint32_t ns;
    const int64_t t = now(v, &ns);
    rec->mtime = rec->ctime = rec->btime = t;
    rec->mtime_ns = rec->ctime_ns = rec->btime_ns = ns;
    TRY(touch_sb(v));
    SB(v)->used_inodes += 1;
    *out = ino;
    *out_entry = e;
    *out_rec = rec;
    return SXFS3_OK;
}

static int inode_free(struct sxfs3_volume* v, uint64_t ino, struct entry* e, struct sxfs3_inode* rec) {
    const uint32_t group = ino_group(ino);
    const uint32_t first = (uint32_t)(sxfs3_ino_chunk(ino) - (uint64_t)group * BPG);
    struct sxfs3_group_desc* gd = GD(v, group);
    for (uint64_t table = gd->chunk_table, guard = 0; table != 0; ++guard) {
        if (guard > SB(v)->total_blocks) {
            return SXFS3_ERR_CORRUPT;
        }
        struct entry* t;
        TRY(load_meta(v, table, SXFS3_KIND_CHUNK_TABLE, 0, &t));
        struct sxfs3_chunk_table* ct = (struct sxfs3_chunk_table*)t->data;
        for (uint32_t i = 0; i < ct->count && i < SXFS3_CHUNK_TABLE_ENTRIES; ++i) {
            if (ct->entries[i].first_block == first) {
                const uint64_t bit = 1ull << sxfs3_ino_slot(ino);
                if ((ct->entries[i].free_mask & bit) != 0) {
                    return SXFS3_ERR_CORRUPT;
                }
                TRY(touch(v, t, K_META));
                ct->entries[i].free_mask |= bit;
                TRY(touch_gd(v, group));
                gd->free_inodes += 1;
                TRY(touch_inode(v, e));
                const uint32_t generation = rec->generation;
                memset(rec, 0, sizeof(*rec));
                rec->generation = generation;
                TRY(touch_sb(v));
                SB(v)->used_inodes -= 1;
                return SXFS3_OK;
            }
        }
        table = ct->next;
    }
    return SXFS3_ERR_CORRUPT;
}

/* ===================================================================== */
/* Extents                                                                */
/* ===================================================================== */

struct elist {
    struct sxfs3_extent* v;
    size_t count;
    size_t capacity;
    uint64_t* nodes;
    size_t node_count;
    size_t node_capacity;
};

static void elist_free(struct elist* list) {
    free(list->v);
    free(list->nodes);
    memset(list, 0, sizeof(*list));
}

static int elist_reserve(struct elist* list, size_t count) {
    if (count <= list->capacity) {
        return SXFS3_OK;
    }
    size_t capacity = list->capacity == 0 ? 16 : list->capacity;
    while (capacity < count) {
        capacity *= 2;
    }
    struct sxfs3_extent* grown = realloc(list->v, capacity * sizeof(*grown));
    if (grown == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    list->v = grown;
    list->capacity = capacity;
    return SXFS3_OK;
}

static int elist_push(struct elist* list, const struct sxfs3_extent* extent) {
    TRY(elist_reserve(list, list->count + 1u));
    list->v[list->count++] = *extent;
    return SXFS3_OK;
}

static int node_push(struct elist* list, uint64_t block) {
    if (list->node_count == list->node_capacity) {
        const size_t capacity = list->node_capacity == 0 ? 8 : list->node_capacity * 2;
        uint64_t* grown = realloc(list->nodes, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        list->nodes = grown;
        list->node_capacity = capacity;
    }
    list->nodes[list->node_count++] = block;
    return SXFS3_OK;
}

static int walk_tree(struct sxfs3_volume* v, uint64_t ino, const struct sxfs3_tree_header* tree, const uint8_t* raw,
                     struct elist* list) {
    for (uint32_t i = 0; i < tree->count; ++i) {
        if (tree->depth == 0) {
            struct sxfs3_extent extent;
            memcpy(&extent, raw + i * SXFS3_EXTENT_SIZE, sizeof(extent));
            if (!sxfs3_extent_valid(&extent, SB(v)->total_blocks)) {
                return SXFS3_ERR_CORRUPT;
            }
            TRY(elist_push(list, &extent));
            continue;
        }
        struct sxfs3_extent_index index;
        memcpy(&index, raw + i * SXFS3_EXTENT_SIZE, sizeof(index));
        struct entry* e;
        TRY(load_meta(v, index.child, SXFS3_KIND_EXTENT_NODE, ino, &e));
        const struct sxfs3_extent_node* node = (const struct sxfs3_extent_node*)e->data;
        if (!sxfs3_tree_header_valid(&node->tree, SXFS3_NODE_EXTENTS) || node->tree.count == 0 ||
            node->tree.depth + 1u != tree->depth) {
            return SXFS3_ERR_CORRUPT;
        }
        TRY(node_push(list, index.child));
        TRY(walk_tree(v, ino, &node->tree, (const uint8_t*)node->entries, list));
    }
    return SXFS3_OK;
}

static int elist_load(struct sxfs3_volume* v, uint64_t ino, const struct sxfs3_inode* rec, struct elist* list) {
    memset(list, 0, sizeof(*list));
    if ((rec->flags & SXFS3_INODE_INLINE) != 0) {
        return SXFS3_OK;
    }
    const struct sxfs3_tree_header* tree = (const struct sxfs3_tree_header*)rec->data;
    if (!sxfs3_tree_header_valid(tree, SXFS3_ROOT_EXTENTS)) {
        return SXFS3_ERR_CORRUPT;
    }
    int rc = walk_tree(v, ino, tree, rec->data + sizeof(*tree), list);
    for (size_t i = 1; rc == SXFS3_OK && i < list->count; ++i) {
        if (list->v[i].logical < list->v[i - 1].logical + list->v[i - 1].length) {
            rc = SXFS3_ERR_CORRUPT;
        }
    }
    if (rc < 0) {
        elist_free(list);
    }
    return rc;
}

/* The index of the extent covering `logical`, or -1; `*next` is the index of
 * the first extent starting after it. */
static long elist_find(const struct elist* list, uint64_t logical, size_t* next) {
    size_t low = 0;
    size_t high = list->count;
    while (low < high) {
        const size_t middle = (low + high) / 2u;
        if (list->v[middle].logical <= logical) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    *next = low;
    if (low > 0) {
        const struct sxfs3_extent* e = &list->v[low - 1u];
        if (logical < e->logical + e->length) {
            return (long)(low - 1u);
        }
    }
    return -1;
}

static int elist_insert(struct elist* list, const struct sxfs3_extent* extent) {
    size_t at;
    elist_find(list, extent->logical, &at);
    TRY(elist_reserve(list, list->count + 1u));
    memmove(&list->v[at + 1u], &list->v[at], (list->count - at) * sizeof(*list->v));
    list->v[at] = *extent;
    ++list->count;
    return SXFS3_OK;
}

/* Removes [from, to) from the list; the blocks it covered are freed when
 * `release` is set. */
static int elist_punch(struct sxfs3_volume* v, struct elist* list, uint64_t from, uint64_t to, int release) {
    struct elist out;
    memset(&out, 0, sizeof(out));
    TRY(elist_reserve(&out, list->count + 1u));
    for (size_t i = 0; i < list->count; ++i) {
        const struct sxfs3_extent e = list->v[i];
        const uint64_t end = e.logical + e.length;
        if (end <= from || e.logical >= to) {
            out.v[out.count++] = e;
            continue;
        }
        const uint64_t cut_from = e.logical > from ? e.logical : from;
        const uint64_t cut_to = end < to ? end : to;
        if (e.logical < cut_from) {
            out.v[out.count++] = (struct sxfs3_extent){e.logical, e.physical, (uint32_t)(cut_from - e.logical), e.flags};
        }
        if (release) {
            const int rc = free_blocks(v, e.physical + (cut_from - e.logical), cut_to - cut_from);
            if (rc < 0) {
                free(out.v);
                return rc;
            }
        }
        if (cut_to < end) {
            TRY(elist_reserve(&out, out.count + 1u));
            out.v[out.count++] =
                (struct sxfs3_extent){cut_to, e.physical + (cut_to - e.logical), (uint32_t)(end - cut_to), e.flags};
        }
    }
    free(list->v);
    list->v = out.v;
    list->count = out.count;
    list->capacity = out.capacity;
    return SXFS3_OK;
}

static void elist_merge(struct elist* list) {
    size_t kept = 0;
    for (size_t i = 0; i < list->count; ++i) {
        if (kept > 0) {
            struct sxfs3_extent* last = &list->v[kept - 1u];
            const struct sxfs3_extent* e = &list->v[i];
            if (last->logical + last->length == e->logical && last->physical + last->length == e->physical &&
                last->flags == e->flags && (uint64_t)last->length + e->length <= 0xFFFFFFFFu) {
                last->length += e->length;
                continue;
            }
        }
        list->v[kept++] = list->v[i];
    }
    list->count = kept;
}

/* Writes the list back as a tree under the inode, reusing its node blocks. */
static int elist_store(struct sxfs3_volume* v, uint64_t ino, struct entry* ie, struct sxfs3_inode* rec,
                       struct elist* list) {
    elist_merge(list);
    uint64_t blocks = 0;
    for (size_t i = 0; i < list->count; ++i) {
        blocks += list->v[i].length;
    }
    size_t level_count[SXFS3_TREE_MAX_DEPTH + 1];
    size_t levels = 0;
    size_t total_nodes = 0;
    size_t width = list->count;
    while (width > SXFS3_ROOT_EXTENTS) {
        if (levels == SXFS3_TREE_MAX_DEPTH) {
            return SXFS3_ERR_NO_SPACE;
        }
        width = (width + SXFS3_NODE_EXTENTS - 1u) / SXFS3_NODE_EXTENTS;
        level_count[levels++] = width;
        total_nodes += width;
    }
    uint64_t* nodes = calloc(total_nodes + 1u, sizeof(*nodes));
    if (nodes == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    int rc = SXFS3_OK;
    size_t have = 0;
    for (; have < total_nodes && have < list->node_count; ++have) {
        nodes[have] = list->nodes[have];
    }
    for (size_t i = have; i < list->node_count && rc == SXFS3_OK; ++i) {
        rc = free_blocks(v, list->nodes[i], 1);
    }
    while (have < total_nodes && rc == SXFS3_OK) {
        uint64_t start;
        uint32_t got;
        rc = alloc_blocks(v, ino_group(ino), (uint32_t)(total_nodes - have), 1, 1, &start, &got);
        for (uint32_t i = 0; rc == SXFS3_OK && i < got; ++i) {
            nodes[have++] = start + i;
        }
    }
    list->node_count = 0;
    for (size_t i = 0; i < total_nodes && rc == SXFS3_OK; ++i) {
        rc = node_push(list, nodes[i]);
    }

    /* Bottom-up: level 0 holds the extents, each level above indexes it. */
    struct sxfs3_extent_index* below = NULL;
    size_t below_count = 0;
    size_t used = 0;
    for (size_t level = 0; level < levels && rc == SXFS3_OK; ++level) {
        const size_t count = level_count[level];
        const size_t items = level == 0 ? list->count : below_count;
        struct sxfs3_extent_index* here = calloc(count, sizeof(*here));
        if (here == NULL) {
            rc = SXFS3_ERR_NO_MEMORY;
            break;
        }
        for (size_t n = 0; n < count && rc == SXFS3_OK; ++n) {
            const uint64_t block = nodes[used++];
            struct entry* e;
            rc = fresh(v, block, K_META, &e);
            if (rc < 0) {
                break;
            }
            struct sxfs3_extent_node* node = (struct sxfs3_extent_node*)e->data;
            node->header = (struct sxfs3_block_header){SXFS3_KIND_EXTENT_NODE, 0, block, 0, ino};
            const size_t first = n * SXFS3_NODE_EXTENTS;
            const size_t in_node = items - first < SXFS3_NODE_EXTENTS ? items - first : SXFS3_NODE_EXTENTS;
            node->tree = (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, (uint16_t)in_node, SXFS3_NODE_EXTENTS,
                                                    (uint16_t)level};
            if (level == 0) {
                memcpy(node->entries, &list->v[first], in_node * sizeof(struct sxfs3_extent));
                here[n] = (struct sxfs3_extent_index){list->v[first].logical, block, 0};
            } else {
                memcpy(node->entries, &below[first], in_node * sizeof(struct sxfs3_extent_index));
                here[n] = (struct sxfs3_extent_index){below[first].logical, block, 0};
            }
        }
        free(below);
        below = here;
        below_count = count;
    }
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, ie);
    }
    if (rc == SXFS3_OK) {
        struct sxfs3_tree_header* tree = (struct sxfs3_tree_header*)rec->data;
        memset(rec->data, 0, sizeof(rec->data));
        *tree = (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, (uint16_t)levels};
        if (levels == 0) {
            tree->count = (uint16_t)list->count;
            memcpy(rec->data + sizeof(*tree), list->v, list->count * sizeof(struct sxfs3_extent));
        } else {
            tree->count = (uint16_t)below_count;
            memcpy(rec->data + sizeof(*tree), below, below_count * sizeof(struct sxfs3_extent_index));
        }
        rec->flags &= (uint16_t)~SXFS3_INODE_INLINE;
        rec->allocated_blocks = blocks + total_nodes + (rec->xattr_block != 0 ? 1u : 0u);
    }
    free(below);
    free(nodes);
    return rc;
}

/* ===================================================================== */
/* File contents                                                          */
/* ===================================================================== */

static int is_type(const struct sxfs3_inode* rec, uint32_t type) {
    return sxfs3_mode_type(rec->mode) == type;
}

/* Writes [pos, end) of the file into `count` blocks starting at file block
 * `logical` and volume block `physical`. Partial blocks are merged with what
 * the block holds when `existing`, with zeros otherwise. */
static int write_span(struct sxfs3_volume* v, uint64_t logical, uint64_t physical, uint64_t count, uint64_t pos,
                      uint64_t end, const uint8_t* data, uint64_t data_offset, int existing) {
    uint8_t* buffer = NULL;
    for (uint64_t i = 0; i < count;) {
        const uint64_t block_start = (logical + i) * BS;
        const uint64_t lo = pos > block_start ? pos - block_start : 0;
        const uint64_t hi = end < block_start + BS ? end - block_start : BS;
        if (lo == 0 && hi == BS) {
            uint64_t n = 1;
            while (i + n < count && end >= (logical + i + n + 1u) * BS) {
                ++n;
            }
            const int rc = io_write(v, physical + i, (uint32_t)n, data + (block_start - data_offset));
            if (rc < 0) {
                free(buffer);
                return rc;
            }
            i += n;
            continue;
        }
        if (buffer == NULL && (buffer = malloc(BS)) == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        if (existing) {
            const int rc = io_read(v, physical + i, 1, buffer);
            if (rc < 0) {
                free(buffer);
                return rc;
            }
        } else {
            memset(buffer, 0, BS);
        }
        memcpy(buffer + lo, data + (block_start + lo - data_offset), (size_t)(hi - lo));
        const int rc = io_write(v, physical + i, 1, buffer);
        if (rc < 0) {
            free(buffer);
            return rc;
        }
        ++i;
    }
    free(buffer);
    return SXFS3_OK;
}

/* Zeros the bytes of the old last block between the old size and the new
 * one, so growing a file never exposes what was past its end. */
static int zero_tail(struct sxfs3_volume* v, const struct elist* list, uint64_t old_size, uint64_t new_size) {
    if (new_size <= old_size || old_size % BS == 0) {
        return SXFS3_OK;
    }
    size_t next;
    const long index = elist_find(list, old_size / BS, &next);
    if (index < 0 || (list->v[index].flags & SXFS3_EXTENT_UNWRITTEN) != 0) {
        return SXFS3_OK;
    }
    const struct sxfs3_extent* e = &list->v[index];
    const uint64_t physical = e->physical + (old_size / BS - e->logical);
    uint8_t* buffer = malloc(BS);
    if (buffer == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    int rc = io_read(v, physical, 1, buffer);
    if (rc == SXFS3_OK) {
        const uint64_t block_start = old_size / BS * BS;
        const uint64_t limit = new_size - block_start < BS ? new_size - block_start : BS;
        memset(buffer + old_size % BS, 0, (size_t)(limit - old_size % BS));
        rc = io_write(v, physical, 1, buffer);
    }
    free(buffer);
    return rc;
}

/* Writes [pos, end) through the extent list, allocating holes near `goal`. */
static int write_blocks(struct sxfs3_volume* v, struct elist* list, uint32_t goal, uint64_t pos, uint64_t end,
                        const uint8_t* data, uint64_t data_offset) {
    while (pos < end) {
        const uint64_t b = pos / BS;
        const uint64_t last = (end + BS - 1u) / BS;
        size_t next;
        const long index = elist_find(list, b, &next);
        if (index >= 0) {
            const struct sxfs3_extent e = list->v[index];
            const uint64_t run_end = e.logical + e.length < last ? e.logical + e.length : last;
            const uint64_t physical = e.physical + (b - e.logical);
            const uint64_t span_end = run_end * BS < end ? run_end * BS : end;
            const int unwritten = (e.flags & SXFS3_EXTENT_UNWRITTEN) != 0;
            TRY(write_span(v, b, physical, run_end - b, pos, span_end, data, data_offset, !unwritten));
            if (unwritten) {
                TRY(elist_punch(v, list, b, run_end, 0));
                const struct sxfs3_extent written = {b, physical, (uint32_t)(run_end - b), 0};
                TRY(elist_insert(list, &written));
            }
            pos = span_end;
            continue;
        }
        uint64_t hole_end = next < list->count ? list->v[next].logical : UINT64_MAX;
        if (hole_end > last) {
            hole_end = last;
        }
        uint64_t want = hole_end - b;
        if (want > 0xFFFFFFFFu) {
            want = 0xFFFFFFFFu;
        }
        uint64_t start;
        uint32_t got;
        TRY(alloc_blocks(v, goal, (uint32_t)want, 1, 1, &start, &got));
        const uint64_t span_end = (b + got) * BS < end ? (b + got) * BS : end;
        TRY(write_span(v, b, start, got, pos, span_end, data, data_offset, 0));
        const struct sxfs3_extent fresh_extent = {b, start, got, 0};
        TRY(elist_insert(list, &fresh_extent));
        goal = (uint32_t)((start + got) / BPG);
        pos = span_end;
    }
    return SXFS3_OK;
}

/* Moves inline contents to a block: the inode gets an empty tree first. */
static int uninline(struct sxfs3_volume* v, uint64_t ino, struct entry* ie, struct sxfs3_inode* rec,
                    struct elist* list) {
    if ((rec->flags & SXFS3_INODE_INLINE) == 0) {
        return SXFS3_OK;
    }
    uint8_t saved[SXFS3_INLINE_CAPACITY];
    const uint64_t size = rec->size;
    memcpy(saved, rec->data, sizeof(saved));
    TRY(touch_inode(v, ie));
    memset(rec->data, 0, sizeof(rec->data));
    *(struct sxfs3_tree_header*)rec->data = (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, 0};
    rec->flags &= (uint16_t)~SXFS3_INODE_INLINE;
    memset(list, 0, sizeof(*list));
    if (size > 0) {
        TRY(write_blocks(v, list, ino_group(ino), 0, size, saved, 0));
    }
    return SXFS3_OK;
}

static int file_inode(struct sxfs3_volume* v, uint64_t ino, struct entry** e, struct sxfs3_inode** rec) {
    TRY(inode_load(v, ino, e, rec));
    if (is_type(*rec, SXFS3_MODE_DIRECTORY)) {
        return SXFS3_ERR_IS_DIR;
    }
    return SXFS3_OK;
}

static int write_step(struct sxfs3_volume* v, uint64_t ino, uint64_t pos, uint64_t end, const uint8_t* data,
                      uint64_t data_offset) {
    struct entry* ie;
    struct sxfs3_inode* rec;
    TRY(file_inode(v, ino, &ie, &rec));
    if (!is_type(rec, SXFS3_MODE_FILE)) {
        return SXFS3_ERR_INVALID;
    }
    if ((rec->flags & SXFS3_INODE_INLINE) != 0 && end <= SXFS3_INLINE_CAPACITY) {
        TRY(touch_inode(v, ie));
        memcpy(rec->data + pos, data + (pos - data_offset), (size_t)(end - pos));
        if (end > rec->size) {
            rec->size = end;
        }
        stamp(v, rec, 1);
        return SXFS3_OK;
    }
    struct elist list;
    int rc;
    if ((rec->flags & SXFS3_INODE_INLINE) != 0) {
        rc = uninline(v, ino, ie, rec, &list);
    } else {
        rc = elist_load(v, ino, rec, &list);
    }
    if (rc == SXFS3_OK && pos > rec->size) {
        rc = zero_tail(v, &list, rec->size, pos);
    }
    if (rc == SXFS3_OK) {
        rc = write_blocks(v, &list, ino_group(ino), pos, end, data, data_offset);
    }
    if (rc == SXFS3_OK) {
        rc = elist_store(v, ino, ie, rec, &list);
    }
    if (rc == SXFS3_OK) {
        if (end > rec->size) {
            rec->size = end;
        }
        stamp(v, rec, 1);
    }
    elist_free(&list);
    return rc;
}

int sxfs3_write(struct sxfs3_volume* v, uint64_t ino, uint64_t offset, const void* data, size_t length) {
    if (length == 0) {
        return SXFS3_OK;
    }
    if (offset > UINT64_MAX - length) {
        return SXFS3_ERR_INVALID;
    }
    op_begin(v);
    int rc = SXFS3_OK;
    const uint64_t end = offset + length;
    for (uint64_t pos = offset; pos < end && rc == SXFS3_OK;) {
        uint64_t step_end = (pos / BS + STEP_BLOCKS) * BS;
        if (step_end > end) {
            step_end = end;
        }
        rc = write_step(v, ino, pos, step_end, (const uint8_t*)data, offset);
        if (rc == SXFS3_OK) {
            rc = step(v, step_end < end);
        }
        pos = step_end;
    }
    return op_end(v, rc);
}

int sxfs3_read(struct sxfs3_volume* v, uint64_t ino, uint64_t offset, void* data, size_t length, size_t* read) {
    *read = 0;
    struct entry* ie;
    struct sxfs3_inode* rec;
    TRY(file_inode(v, ino, &ie, &rec));
    if (!is_type(rec, SXFS3_MODE_FILE)) {
        return SXFS3_ERR_INVALID;
    }
    if (offset >= rec->size) {
        return SXFS3_OK;
    }
    if (length > rec->size - offset) {
        length = (size_t)(rec->size - offset);
    }
    if ((rec->flags & SXFS3_INODE_INLINE) != 0) {
        memcpy(data, rec->data + offset, length);
        *read = length;
        return SXFS3_OK;
    }
    struct elist list;
    TRY(elist_load(v, ino, rec, &list));
    uint8_t* out = (uint8_t*)data;
    uint8_t* buffer = malloc(BS);
    int rc = buffer == NULL ? SXFS3_ERR_NO_MEMORY : SXFS3_OK;
    for (uint64_t pos = offset; pos < offset + length && rc == SXFS3_OK;) {
        const uint64_t b = pos / BS;
        const uint64_t lo = pos % BS;
        const uint64_t n = offset + length - pos < BS - lo ? offset + length - pos : BS - lo;
        size_t next;
        const long index = elist_find(&list, b, &next);
        if (index < 0 || (list.v[index].flags & SXFS3_EXTENT_UNWRITTEN) != 0) {
            memset(out + (pos - offset), 0, (size_t)n);
        } else {
            rc = io_read(v, list.v[index].physical + (b - list.v[index].logical), 1, buffer);
            if (rc == SXFS3_OK) {
                memcpy(out + (pos - offset), buffer + lo, (size_t)n);
            }
        }
        pos += n;
    }
    free(buffer);
    elist_free(&list);
    if (rc == SXFS3_OK) {
        *read = length;
    }
    return rc;
}

/* Frees the extents past file block `keep`, at most STEP_EXTENTS at a time
 * from the end, committing between steps. */
static int release_tail(struct sxfs3_volume* v, uint64_t ino, uint64_t keep) {
    for (;;) {
        struct entry* ie;
        struct sxfs3_inode* rec;
        TRY(inode_load(v, ino, &ie, &rec));
        if ((rec->flags & SXFS3_INODE_INLINE) != 0) {
            return SXFS3_OK;
        }
        struct elist list;
        TRY(elist_load(v, ino, rec, &list));
        if (list.count == 0 || list.v[list.count - 1u].logical + list.v[list.count - 1u].length <= keep) {
            elist_free(&list);
            return SXFS3_OK;
        }
        uint64_t from = keep;
        if (list.count > STEP_EXTENTS && list.v[list.count - STEP_EXTENTS].logical > keep) {
            from = list.v[list.count - STEP_EXTENTS].logical;
        }
        int rc = elist_punch(v, &list, from, UINT64_MAX, 1);
        if (rc == SXFS3_OK) {
            rc = elist_store(v, ino, ie, rec, &list);
        }
        elist_free(&list);
        TRY(rc);
        TRY(step(v, from > keep));
    }
}

int sxfs3_truncate(struct sxfs3_volume* v, uint64_t ino, uint64_t size) {
    op_begin(v);
    struct entry* ie;
    struct sxfs3_inode* rec;
    int rc = file_inode(v, ino, &ie, &rec);
    if (rc == SXFS3_OK && is_type(rec, SXFS3_MODE_SYMLINK)) {
        rc = SXFS3_ERR_INVALID;
    }
    if (rc == SXFS3_OK && (rec->flags & SXFS3_INODE_INLINE) != 0) {
        if (size <= SXFS3_INLINE_CAPACITY) {
            rc = touch_inode(v, ie);
            if (rc == SXFS3_OK) {
                if (size < rec->size) {
                    memset(rec->data + size, 0, (size_t)(SXFS3_INLINE_CAPACITY - size));
                }
                rec->size = size;
                stamp(v, rec, 1);
            }
            return op_end(v, rc);
        }
        struct elist list;
        rc = uninline(v, ino, ie, rec, &list);
        if (rc == SXFS3_OK) {
            rc = elist_store(v, ino, ie, rec, &list);
        }
        elist_free(&list);
    }
    if (rc == SXFS3_OK) {
        struct elist list;
        rc = elist_load(v, ino, rec, &list);
        if (rc == SXFS3_OK) {
            rc = zero_tail(v, &list, rec->size, size);
        }
        elist_free(&list);
    }
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, ie);
    }
    if (rc == SXFS3_OK) {
        const uint64_t old = rec->size;
        rec->size = size;
        stamp(v, rec, 1);
        if (size < old) {
            rc = release_tail(v, ino, (size + BS - 1u) / BS);
        }
    }
    return op_end(v, rc);
}

int sxfs3_replace(struct sxfs3_volume* v, uint64_t ino, const void* data, size_t length) {
    if (length == 0) {
        return sxfs3_truncate(v, ino, 0);
    }
    if (data == NULL) {
        return SXFS3_ERR_INVALID;
    }
    op_begin(v);
    struct entry* ie;
    struct sxfs3_inode* rec;
    int rc = file_inode(v, ino, &ie, &rec);
    if (rc == SXFS3_OK && !is_type(rec, SXFS3_MODE_FILE)) {
        rc = SXFS3_ERR_INVALID;
    }
    if (rc == SXFS3_OK && (rec->flags & SXFS3_INODE_INLINE) != 0) {
        if (length <= SXFS3_INLINE_CAPACITY) {
            rc = touch_inode(v, ie);
            if (rc == SXFS3_OK) {
                memcpy(rec->data, data, length);
                if (length < SXFS3_INLINE_CAPACITY) {
                    memset(rec->data + length, 0, SXFS3_INLINE_CAPACITY - length);
                }
                rec->size = length;
                stamp(v, rec, 1);
            }
            return op_end(v, rc);
        }
        /* Growing past inline capacity: drop old inline bytes directly rather
         * than allocating a data block for them only to discard it. */
        rc = touch_inode(v, ie);
        if (rc == SXFS3_OK) {
            memset(rec->data, 0, sizeof(rec->data));
            *(struct sxfs3_tree_header*)rec->data =
                (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, 0};
            rec->flags &= (uint16_t)~SXFS3_INODE_INLINE;
            rec->size = 0;
        }
    } else if (rc == SXFS3_OK) {
        rc = touch_inode(v, ie);
        if (rc == SXFS3_OK) {
            rec->size = 0;
            stamp(v, rec, 1);
            rc = release_tail(v, ino, 0);
        }
    }
    uint64_t pos = 0;
    while (pos < length && rc == SXFS3_OK) {
        uint64_t step_end = (pos / BS + STEP_BLOCKS) * BS;
        if (step_end > length) {
            step_end = length;
        }
        rc = write_step(v, ino, pos, step_end, (const uint8_t*)data, 0);
        if (rc == SXFS3_OK) {
            rc = step(v, step_end < length);
            pos = step_end;
        }
    }
    /* If the first write step hit NO_SPACE while old blocks were still held for
     * rollback/replay, abort the combined transaction, commit and checkpoint
     * the truncation so those blocks become allocatable, and write the new
     * contents. */
    const int retry_split =
        rc == SXFS3_ERR_NO_SPACE && pos == 0 && v->tx_freed.count > v->op_freed_mark && !v->batch;
    rc = op_end(v, rc);
    if (retry_split) {
        rc = sxfs3_truncate(v, ino, 0);
        if (rc == SXFS3_OK) {
            rc = checkpoint(v);
        }
        if (rc == SXFS3_OK) {
            rc = sxfs3_write(v, ino, 0, data, length);
        }
    }
    return rc;
}

int sxfs3_fallocate(struct sxfs3_volume* v, uint64_t ino, uint64_t offset, uint64_t length) {
    if (length == 0 || offset > UINT64_MAX - length) {
        return SXFS3_ERR_INVALID;
    }
    op_begin(v);
    int rc = SXFS3_OK;
    const uint64_t first = offset / BS;
    const uint64_t last = (offset + length + BS - 1u) / BS;
    for (uint64_t b = first; b < last && rc == SXFS3_OK;) {
        const uint64_t step_last = last - b > STEP_BLOCKS ? b + STEP_BLOCKS : last;
        struct entry* ie;
        struct sxfs3_inode* rec;
        struct elist list;
        memset(&list, 0, sizeof(list));
        rc = file_inode(v, ino, &ie, &rec);
        if (rc == SXFS3_OK && !is_type(rec, SXFS3_MODE_FILE)) {
            rc = SXFS3_ERR_INVALID;
        }
        if (rc == SXFS3_OK) {
            rc = (rec->flags & SXFS3_INODE_INLINE) != 0 ? uninline(v, ino, ie, rec, &list)
                                                         : elist_load(v, ino, rec, &list);
        }
        for (uint64_t at = b; at < step_last && rc == SXFS3_OK;) {
            size_t next;
            const long index = elist_find(&list, at, &next);
            if (index >= 0) {
                at = list.v[index].logical + list.v[index].length;
                continue;
            }
            uint64_t hole_end = next < list.count ? list.v[next].logical : step_last;
            if (hole_end > step_last) {
                hole_end = step_last;
            }
            uint64_t start;
            uint32_t got;
            rc = alloc_blocks(v, ino_group(ino), (uint32_t)(hole_end - at), 1, 1, &start, &got);
            if (rc == SXFS3_OK) {
                const struct sxfs3_extent e = {at, start, got, SXFS3_EXTENT_UNWRITTEN};
                rc = elist_insert(&list, &e);
                at += got;
            }
        }
        const uint64_t new_size = step_last * BS < offset + length ? step_last * BS : offset + length;
        if (rc == SXFS3_OK && new_size > rec->size) {
            rc = zero_tail(v, &list, rec->size, new_size);
        }
        if (rc == SXFS3_OK) {
            rc = elist_store(v, ino, ie, rec, &list);
        }
        if (rc == SXFS3_OK) {
            if (new_size > rec->size) {
                rec->size = new_size;
            }
            stamp(v, rec, 0);
            rc = step(v, step_last < last);
        }
        elist_free(&list);
        b = step_last;
    }
    return op_end(v, rc);
}

int sxfs3_readlink(struct sxfs3_volume* v, uint64_t ino, char* target, size_t capacity, size_t* length) {
    struct entry* ie;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &ie, &rec));
    if (!is_type(rec, SXFS3_MODE_SYMLINK)) {
        return SXFS3_ERR_INVALID;
    }
    *length = (size_t)rec->size;
    if (capacity < rec->size) {
        return SXFS3_ERR_TOO_LONG;
    }
    if ((rec->flags & SXFS3_INODE_INLINE) != 0) {
        memcpy(target, rec->data, (size_t)rec->size);
        return SXFS3_OK;
    }
    struct elist list;
    TRY(elist_load(v, ino, rec, &list));
    uint8_t* buffer = malloc(BS);
    int rc = buffer == NULL ? SXFS3_ERR_NO_MEMORY : SXFS3_OK;
    size_t next;
    const long index = rc == SXFS3_OK ? elist_find(&list, 0, &next) : -1;
    if (rc == SXFS3_OK && index < 0) {
        rc = SXFS3_ERR_CORRUPT;
    }
    if (rc == SXFS3_OK) {
        rc = io_read(v, list.v[index].physical, 1, buffer);
    }
    if (rc == SXFS3_OK) {
        memcpy(target, buffer, (size_t)rec->size);
    }
    free(buffer);
    elist_free(&list);
    return rc;
}

/* ===================================================================== */
/* Directories                                                            */
/* ===================================================================== */

struct dir {
    uint64_t ino;
    struct entry* ie;
    struct sxfs3_inode* rec;
    struct elist list;
};

static int dir_open(struct sxfs3_volume* v, uint64_t ino, struct dir* d) {
    memset(d, 0, sizeof(*d));
    d->ino = ino;
    TRY(inode_load(v, ino, &d->ie, &d->rec));
    if (!is_type(d->rec, SXFS3_MODE_DIRECTORY)) {
        return SXFS3_ERR_NOT_DIR;
    }
    TRY(elist_load(v, ino, d->rec, &d->list));
    return SXFS3_OK;
}

static void dir_close(struct dir* d) {
    elist_free(&d->list);
}

static int dir_map(const struct dir* d, uint64_t logical, uint64_t* physical) {
    size_t next;
    const long index = elist_find(&d->list, logical, &next);
    if (index < 0 || (d->list.v[index].flags & SXFS3_EXTENT_UNWRITTEN) != 0 ||
        logical >= d->rec->size / BS) {
        return SXFS3_ERR_CORRUPT;
    }
    *physical = d->list.v[index].physical + (logical - d->list.v[index].logical);
    return SXFS3_OK;
}

static int dir_block(struct sxfs3_volume* v, const struct dir* d, uint64_t logical, uint32_t kind,
                     struct entry** out) {
    uint64_t physical;
    TRY(dir_map(d, logical, &physical));
    TRY(load_meta(v, physical, kind, d->ino, out));
    if (kind == SXFS3_KIND_DIR_INDEX && !sxfs3_dir_index_valid((const struct sxfs3_dir_index*)(*out)->data)) {
        return SXFS3_ERR_CORRUPT;
    }
    return SXFS3_OK;
}

/* Appends a block to the directory and returns its logical number. */
static int dir_append(struct sxfs3_volume* v, struct dir* d, uint32_t kind, struct entry** out, uint32_t* logical) {
    const uint64_t at = d->rec->size / BS;
    if (at >= 0xFFFFFFFFu) {
        return SXFS3_ERR_NO_SPACE;
    }
    uint32_t goal = ino_group(d->ino);
    if (d->list.count > 0) {
        const struct sxfs3_extent* last = &d->list.v[d->list.count - 1u];
        goal = (uint32_t)((last->physical + last->length) / BPG);
    }
    uint64_t block;
    uint32_t got;
    TRY(alloc_blocks(v, goal, 1, 1, 1, &block, &got));
    TRY(fresh(v, block, K_META, out));
    *(struct sxfs3_block_header*)(*out)->data = (struct sxfs3_block_header){kind, 0, block, 0, d->ino};
    const struct sxfs3_extent e = {at, block, 1, 0};
    TRY(elist_insert(&d->list, &e));
    TRY(elist_store(v, d->ino, d->ie, d->rec, &d->list));
    d->rec->size += BS;
    *logical = (uint32_t)at;
    return SXFS3_OK;
}

static void leaf_init(uint8_t* block) {
    struct sxfs3_dir_record* r = (struct sxfs3_dir_record*)(block + LEAF_START);
    memset(block + LEAF_START, 0, LEAF_ROOM);
    r->record_length = (uint16_t)LEAF_ROOM;
}

/* Walks a leaf's records, checking each; `visit` returns nonzero to stop. */
struct leaf_cursor {
    uint32_t offset;
    uint32_t previous; /* 0: none */
};

static int leaf_next(const uint8_t* block, struct leaf_cursor* c, const struct sxfs3_dir_record** out) {
    if (c->offset >= BS) {
        return 0;
    }
    const uint32_t length = sxfs3_dir_record_check(block, c->offset);
    if (length == 0) {
        return SXFS3_ERR_CORRUPT;
    }
    *out = (const struct sxfs3_dir_record*)(block + c->offset);
    return 1;
}

static void leaf_advance(struct leaf_cursor* c, const struct sxfs3_dir_record* r) {
    c->previous = c->offset;
    c->offset += r->record_length;
}

struct found {
    struct entry* leaf;
    uint32_t offset;
    uint32_t previous;
    uint64_t ino;
    uint8_t type;
};

static int leaf_search(struct entry* leaf, const char* name, uint32_t length, struct found* f) {
    struct leaf_cursor c = {LEAF_START, 0};
    const struct sxfs3_dir_record* r;
    int rc;
    while ((rc = leaf_next(leaf->data, &c, &r)) == 1) {
        if (r->ino != 0 && r->name_length == length &&
            memcmp((const uint8_t*)r + SXFS3_DIR_RECORD_HEADER, name, length) == 0) {
            f->leaf = leaf;
            f->offset = c.offset;
            f->previous = c.previous;
            f->ino = r->ino;
            f->type = r->type;
            return 1;
        }
        leaf_advance(&c, r);
    }
    return rc;
}

/* Where a record of `need` bytes fits in the leaf, or 0. */
static int leaf_room(const uint8_t* block, uint32_t need, uint32_t* where) {
    struct leaf_cursor c = {LEAF_START, 0};
    const struct sxfs3_dir_record* r;
    int rc;
    while ((rc = leaf_next(block, &c, &r)) == 1) {
        const uint32_t used = r->ino == 0 ? 0 : sxfs3_dir_record_size(r->name_length);
        if (r->record_length - used >= need) {
            *where = c.offset;
            return 1;
        }
        leaf_advance(&c, r);
    }
    return rc;
}

static void leaf_put(uint8_t* block, uint32_t offset, const char* name, uint32_t length, uint64_t ino, uint8_t type) {
    struct sxfs3_dir_record* r = (struct sxfs3_dir_record*)(block + offset);
    uint32_t at = offset;
    uint32_t record_length = r->record_length;
    if (r->ino != 0) {
        const uint32_t used = sxfs3_dir_record_size(r->name_length);
        r->record_length = (uint16_t)used;
        at = offset + used;
        record_length -= used;
    }
    memset(block + at, 0, record_length);
    struct sxfs3_dir_record* n = (struct sxfs3_dir_record*)(block + at);
    n->ino = ino;
    n->record_length = (uint16_t)record_length;
    n->name_length = (uint8_t)length;
    n->type = type;
    memcpy(block + at + SXFS3_DIR_RECORD_HEADER, name, length);
}

static void leaf_remove(uint8_t* block, uint32_t offset, uint32_t previous) {
    struct sxfs3_dir_record* r = (struct sxfs3_dir_record*)(block + offset);
    const uint16_t length = r->record_length;
    if (previous != 0) {
        ((struct sxfs3_dir_record*)(block + previous))->record_length += length;
        memset(block + offset, 0, length);
    } else {
        memset(block + offset, 0, length);
        r->record_length = length;
    }
}

struct record {
    uint32_t hash;
    uint64_t ino;
    uint8_t type;
    uint8_t length;
    char name[SXFS3_MAX_NAME];
};

static int record_order(const void* a, const void* b) {
    const struct record* x = (const struct record*)a;
    const struct record* y = (const struct record*)b;
    if (x->hash != y->hash) {
        return x->hash < y->hash ? -1 : 1;
    }
    const uint32_t n = x->length < y->length ? x->length : y->length;
    const int c = memcmp(x->name, y->name, n);
    return c != 0 ? c : (int)x->length - (int)y->length;
}

static void leaf_write(uint8_t* block, const struct record* records, size_t count) {
    leaf_init(block);
    uint32_t offset = LEAF_START;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t size = i + 1u == count ? BS - offset : sxfs3_dir_record_size(records[i].length);
        struct sxfs3_dir_record* r = (struct sxfs3_dir_record*)(block + offset);
        r->ino = records[i].ino;
        r->record_length = (uint16_t)size;
        r->name_length = records[i].length;
        r->type = records[i].type;
        memcpy(block + offset + SXFS3_DIR_RECORD_HEADER, records[i].name, records[i].length);
        offset += size;
    }
}

/* The records of a leaf plus one more, sorted by hash and name. */
static int leaf_gather(struct sxfs3_volume* v, const uint8_t* block, const struct record* extra,
                       struct record** out, size_t* count) {
    struct record* records = malloc((LEAF_ROOM / 16u + 2u) * sizeof(*records));
    if (records == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    size_t n = 0;
    struct leaf_cursor c = {LEAF_START, 0};
    const struct sxfs3_dir_record* r;
    int rc;
    while ((rc = leaf_next(block, &c, &r)) == 1) {
        if (r->ino != 0) {
            struct record* x = &records[n++];
            x->ino = r->ino;
            x->type = r->type;
            x->length = r->name_length;
            memcpy(x->name, (const uint8_t*)r + SXFS3_DIR_RECORD_HEADER, r->name_length);
            x->hash = sxfs3_name_hash(SB(v), x->name, x->length);
        }
        leaf_advance(&c, r);
    }
    if (rc < 0) {
        free(records);
        return rc;
    }
    records[n++] = *extra;
    qsort(records, n, sizeof(*records), record_order);
    *out = records;
    *count = n;
    return SXFS3_OK;
}

/* Where to cut sorted records into two leaves: a hash boundary nearest the
 * middle when one fits, otherwise any cut (the entry then continues). */
static size_t split_point(const struct record* records, size_t count, int* continues) {
    uint32_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        total += sxfs3_dir_record_size(records[i].length);
    }
    size_t best = 0;
    uint32_t best_distance = UINT32_MAX;
    int best_boundary = 0;
    uint32_t prefix = 0;
    for (size_t cut = 1; cut < count; ++cut) {
        prefix += sxfs3_dir_record_size(records[cut - 1u].length);
        if (prefix > LEAF_ROOM || total - prefix > LEAF_ROOM) {
            continue;
        }
        const int boundary = records[cut - 1u].hash != records[cut].hash;
        const uint32_t distance = prefix * 2u > total ? prefix * 2u - total : total - prefix * 2u;
        if ((boundary && !best_boundary) || (boundary == best_boundary && distance < best_distance)) {
            best = cut;
            best_distance = distance;
            best_boundary = boundary;
        }
    }
    *continues = !best_boundary;
    return best;
}

static uint32_t base_hash(uint32_t hash) {
    return hash & ~(uint32_t)SXFS3_HASH_CONTINUES;
}

/* The entries of an index block that cover `hash`: [*first, *last]. */
static void index_candidates(const struct sxfs3_dir_index* x, uint32_t hash, uint32_t* first, uint32_t* last) {
    uint32_t low = 0;
    uint32_t high = x->count;
    while (low < high) {
        const uint32_t middle = (low + high) / 2u;
        if (base_hash(x->entries[middle].hash) <= hash) {
            low = middle + 1u;
        } else {
            high = middle;
        }
    }
    uint32_t j = low == 0 ? 0 : low - 1u;
    *last = j;
    while (j > 0 && (x->entries[j].hash & SXFS3_HASH_CONTINUES) != 0 && base_hash(x->entries[j].hash) == hash) {
        --j;
    }
    *first = j;
}

static void index_insert(struct sxfs3_dir_index* x, uint32_t at, uint32_t hash, uint32_t logical) {
    memmove(&x->entries[at + 1u], &x->entries[at], (x->count - at) * sizeof(x->entries[0]));
    x->entries[at] = (struct sxfs3_dir_index_entry){hash, logical};
    ++x->count;
}

/* A leaf found through the index, and the index entry that leads to it. */
struct leaf_ref {
    uint32_t logical;
    struct entry* index; /* the index block holding the entry */
    uint32_t position;
    struct entry* root;
    uint32_t root_position;
};

/* Calls `visit` on each leaf that may hold `hash`, in order, until it returns
 * nonzero. */
typedef int (*leaf_visit)(struct sxfs3_volume* v, struct dir* d, const struct leaf_ref* ref, void* cookie);

static int each_candidate(struct sxfs3_volume* v, struct dir* d, uint32_t hash, leaf_visit visit, void* cookie) {
    struct entry* root;
    TRY(dir_block(v, d, 0, SXFS3_KIND_DIR_INDEX, &root));
    const struct sxfs3_dir_index* x = (const struct sxfs3_dir_index*)root->data;
    uint32_t first;
    uint32_t last;
    index_candidates(x, hash, &first, &last);
    for (uint32_t i = first; i <= last; ++i) {
        if (x->depth == 0) {
            const struct leaf_ref ref = {x->entries[i].logical_block, root, i, root, i};
            const int rc = visit(v, d, &ref, cookie);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        struct entry* node;
        TRY(dir_block(v, d, x->entries[i].logical_block, SXFS3_KIND_DIR_INDEX, &node));
        const struct sxfs3_dir_index* y = (const struct sxfs3_dir_index*)node->data;
        if (y->depth != 0) {
            return SXFS3_ERR_CORRUPT;
        }
        uint32_t node_first;
        uint32_t node_last;
        index_candidates(y, hash, &node_first, &node_last);
        for (uint32_t j = node_first; j <= node_last; ++j) {
            const struct leaf_ref ref = {y->entries[j].logical_block, node, j, root, i};
            const int rc = visit(v, d, &ref, cookie);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

struct find_args {
    const char* name;
    uint32_t length;
    struct found* found;
};

static int find_visit(struct sxfs3_volume* v, struct dir* d, const struct leaf_ref* ref, void* cookie) {
    struct find_args* a = (struct find_args*)cookie;
    struct entry* leaf;
    TRY(dir_block(v, d, ref->logical, SXFS3_KIND_DIR_LEAF, &leaf));
    return leaf_search(leaf, a->name, a->length, a->found);
}

/* 1 and *f filled when the name is in the directory, 0 when it is not. */
static int dir_find(struct sxfs3_volume* v, struct dir* d, const char* name, uint32_t length, struct found* f) {
    if (d->rec->size == 0) {
        return 0;
    }
    if ((d->rec->flags & SXFS3_INODE_INDEXED) == 0) {
        struct entry* leaf;
        TRY(dir_block(v, d, 0, SXFS3_KIND_DIR_LEAF, &leaf));
        return leaf_search(leaf, name, length, f);
    }
    struct find_args a = {name, length, f};
    return each_candidate(v, d, sxfs3_name_hash(SB(v), name, length), find_visit, &a);
}

struct insert_args {
    const struct record* record;
    struct leaf_ref last;
    int seen;
};

static int insert_visit(struct sxfs3_volume* v, struct dir* d, const struct leaf_ref* ref, void* cookie) {
    struct insert_args* a = (struct insert_args*)cookie;
    struct entry* leaf;
    TRY(dir_block(v, d, ref->logical, SXFS3_KIND_DIR_LEAF, &leaf));
    uint32_t where;
    const int room = leaf_room(leaf->data, sxfs3_dir_record_size(a->record->length), &where);
    if (room < 0) {
        return room;
    }
    if (room == 1) {
        TRY(touch(v, leaf, K_META));
        leaf_put(leaf->data, where, a->record->name, a->record->length, a->record->ino, a->record->type);
        return 1;
    }
    a->last = *ref;
    a->seen = 1;
    return 0;
}

/* Splits an index block that is full, given the entry to add at `at`. The
 * upper half moves to a new node; returns the hash its root entry needs. */
static int index_split(struct sxfs3_volume* v, struct dir* d, struct sxfs3_dir_index* full, uint32_t at,
                       uint32_t hash, uint32_t logical, uint32_t* new_logical, uint32_t* new_hash) {
    struct sxfs3_dir_index_entry* all = malloc((SXFS3_DIR_INDEX_ENTRIES + 1u) * sizeof(*all));
    if (all == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    memcpy(all, full->entries, at * sizeof(*all));
    all[at] = (struct sxfs3_dir_index_entry){hash, logical};
    memcpy(&all[at + 1u], &full->entries[at], (full->count - at) * sizeof(*all));
    const uint32_t total = full->count + 1u;
    const uint32_t keep = total / 2u;
    struct entry* node;
    uint32_t node_logical;
    int rc = dir_append(v, d, SXFS3_KIND_DIR_INDEX, &node, &node_logical);
    if (rc == SXFS3_OK) {
        struct sxfs3_dir_index* y = (struct sxfs3_dir_index*)node->data;
        y->capacity = SXFS3_DIR_INDEX_ENTRIES;
        y->depth = 0;
        y->count = (uint16_t)(total - keep);
        memcpy(y->entries, &all[keep], (total - keep) * sizeof(*all));
        *new_hash = y->entries[0].hash;
        y->entries[0].hash = 0;
        memset(&full->entries[0], 0, sizeof(full->entries));
        memcpy(full->entries, all, keep * sizeof(*all));
        full->count = (uint16_t)keep;
        *new_logical = node_logical;
    }
    free(all);
    return rc;
}

/* Adds the index entry for a new leaf after `ref`'s entry. */
static int index_add(struct sxfs3_volume* v, struct dir* d, const struct leaf_ref* ref, uint32_t hash,
                     uint32_t logical) {
    struct sxfs3_dir_index* x = (struct sxfs3_dir_index*)ref->index->data;
    TRY(touch(v, ref->index, K_META));
    if (x->count < SXFS3_DIR_INDEX_ENTRIES) {
        index_insert(x, ref->position + 1u, hash, logical);
        return SXFS3_OK;
    }
    struct sxfs3_dir_index* root = (struct sxfs3_dir_index*)ref->root->data;
    if (ref->index == ref->root) {
        /* The root is full at depth 0: its entries move into two nodes. */
        struct entry* left;
        uint32_t left_logical;
        TRY(dir_append(v, d, SXFS3_KIND_DIR_INDEX, &left, &left_logical));
        struct sxfs3_dir_index* y = (struct sxfs3_dir_index*)left->data;
        y->capacity = SXFS3_DIR_INDEX_ENTRIES;
        y->count = root->count;
        memcpy(y->entries, root->entries, root->count * sizeof(root->entries[0]));
        uint32_t right_logical;
        uint32_t right_hash;
        TRY(index_split(v, d, y, ref->position + 1u, hash, logical, &right_logical, &right_hash));
        TRY(touch(v, ref->root, K_META));
        memset(root->entries, 0, sizeof(root->entries));
        root->depth = 1;
        root->count = 2;
        root->entries[0] = (struct sxfs3_dir_index_entry){0, left_logical};
        root->entries[1] = (struct sxfs3_dir_index_entry){right_hash, right_logical};
        return SXFS3_OK;
    }
    if (root->count == SXFS3_DIR_INDEX_ENTRIES) {
        return SXFS3_ERR_NO_SPACE;
    }
    uint32_t right_logical;
    uint32_t right_hash;
    TRY(index_split(v, d, x, ref->position + 1u, hash, logical, &right_logical, &right_hash));
    TRY(touch(v, ref->root, K_META));
    index_insert(root, ref->root_position + 1u, right_hash, right_logical);
    return SXFS3_OK;
}

/* Splits the leaf `ref` names, with `extra` added, into it and a new leaf. */
static int leaf_split(struct sxfs3_volume* v, struct dir* d, const struct leaf_ref* ref, const struct record* extra) {
    struct entry* leaf;
    TRY(dir_block(v, d, ref->logical, SXFS3_KIND_DIR_LEAF, &leaf));
    struct record* records;
    size_t count;
    TRY(leaf_gather(v, leaf->data, extra, &records, &count));
    int continues;
    const size_t cut = split_point(records, count, &continues);
    int rc = cut == 0 ? SXFS3_ERR_CORRUPT : SXFS3_OK;
    struct entry* upper = NULL;
    uint32_t upper_logical = 0;
    if (rc == SXFS3_OK) {
        rc = dir_append(v, d, SXFS3_KIND_DIR_LEAF, &upper, &upper_logical);
    }
    if (rc == SXFS3_OK) {
        rc = touch(v, leaf, K_META);
    }
    if (rc == SXFS3_OK) {
        leaf_write(leaf->data, records, cut);
        leaf_write(upper->data, records + cut, count - cut);
        rc = index_add(v, d, ref, records[cut].hash | (continues ? SXFS3_HASH_CONTINUES : 0u), upper_logical);
    }
    free(records);
    return rc;
}

static int dir_insert(struct sxfs3_volume* v, struct dir* d, const char* name, uint32_t length, uint64_t ino,
                      uint8_t type) {
    struct record r;
    r.ino = ino;
    r.type = type;
    r.length = (uint8_t)length;
    memcpy(r.name, name, length);
    r.hash = sxfs3_name_hash(SB(v), name, length);
    const uint32_t need = sxfs3_dir_record_size(length);
    if (d->rec->size == 0) {
        struct entry* leaf;
        uint32_t logical;
        TRY(dir_append(v, d, SXFS3_KIND_DIR_LEAF, &leaf, &logical));
        leaf_init(leaf->data);
        leaf_put(leaf->data, LEAF_START, name, length, ino, type);
        return SXFS3_OK;
    }
    if ((d->rec->flags & SXFS3_INODE_INDEXED) == 0) {
        struct entry* leaf;
        TRY(dir_block(v, d, 0, SXFS3_KIND_DIR_LEAF, &leaf));
        uint32_t where;
        const int room = leaf_room(leaf->data, need, &where);
        TRY(room);
        if (room == 1) {
            TRY(touch(v, leaf, K_META));
            leaf_put(leaf->data, where, name, length, ino, type);
            return SXFS3_OK;
        }
        /* The second block: logical 0 becomes the index root over two leaves. */
        struct record* records;
        size_t count;
        TRY(leaf_gather(v, leaf->data, &r, &records, &count));
        int continues;
        const size_t cut = split_point(records, count, &continues);
        struct entry* lower;
        struct entry* upper;
        uint32_t lower_logical;
        uint32_t upper_logical;
        int rc = cut == 0 ? SXFS3_ERR_CORRUPT : SXFS3_OK;
        if (rc == SXFS3_OK) {
            rc = dir_append(v, d, SXFS3_KIND_DIR_LEAF, &lower, &lower_logical);
        }
        if (rc == SXFS3_OK) {
            rc = dir_append(v, d, SXFS3_KIND_DIR_LEAF, &upper, &upper_logical);
        }
        if (rc == SXFS3_OK) {
            leaf_write(lower->data, records, cut);
            leaf_write(upper->data, records + cut, count - cut);
            uint64_t physical;
            rc = dir_map(d, 0, &physical);
            struct entry* root;
            if (rc == SXFS3_OK) {
                rc = fresh(v, physical, K_META, &root);
            }
            if (rc == SXFS3_OK) {
                struct sxfs3_dir_index* x = (struct sxfs3_dir_index*)root->data;
                x->header = (struct sxfs3_block_header){SXFS3_KIND_DIR_INDEX, 0, physical, 0, d->ino};
                x->capacity = SXFS3_DIR_INDEX_ENTRIES;
                x->count = 2;
                x->entries[0] = (struct sxfs3_dir_index_entry){0, lower_logical};
                x->entries[1] = (struct sxfs3_dir_index_entry){
                    records[cut].hash | (continues ? SXFS3_HASH_CONTINUES : 0u), upper_logical};
                rc = touch_inode(v, d->ie);
            }
            if (rc == SXFS3_OK) {
                d->rec->flags |= SXFS3_INODE_INDEXED;
            }
        }
        free(records);
        return rc;
    }
    struct insert_args a = {&r, {0, NULL, 0, NULL, 0}, 0};
    const int rc = each_candidate(v, d, r.hash, insert_visit, &a);
    TRY(rc);
    if (rc == 1) {
        return SXFS3_OK;
    }
    if (!a.seen) {
        return SXFS3_ERR_CORRUPT;
    }
    return leaf_split(v, d, &a.last, &r);
}

static int dir_remove(struct sxfs3_volume* v, struct dir* d, const char* name, uint32_t length) {
    struct found f;
    const int rc = dir_find(v, d, name, length, &f);
    TRY(rc);
    if (rc == 0) {
        return SXFS3_ERR_NOT_FOUND;
    }
    TRY(touch(v, f.leaf, K_META));
    leaf_remove(f.leaf->data, f.offset, f.previous);
    return SXFS3_OK;
}

/* Visits every record of every leaf in logical order. */
typedef int (*record_visit)(void* cookie, const struct sxfs3_dir_record* record);

static int dir_each(struct sxfs3_volume* v, struct dir* d, record_visit visit, void* cookie) {
    const uint64_t blocks = d->rec->size / BS;
    const int indexed = (d->rec->flags & SXFS3_INODE_INDEXED) != 0;
    for (uint64_t logical = indexed ? 1u : 0u; logical < blocks; ++logical) {
        uint64_t physical;
        TRY(dir_map(d, logical, &physical));
        struct entry* e;
        TRY(load(v, physical, &e));
        if (((const struct sxfs3_block_header*)e->data)->magic == SXFS3_KIND_DIR_INDEX) {
            TRY(load_meta(v, physical, SXFS3_KIND_DIR_INDEX, d->ino, &e));
            continue;
        }
        TRY(load_meta(v, physical, SXFS3_KIND_DIR_LEAF, d->ino, &e));
        struct leaf_cursor c = {LEAF_START, 0};
        const struct sxfs3_dir_record* r;
        int rc;
        while ((rc = leaf_next(e->data, &c, &r)) == 1) {
            if (r->ino != 0) {
                const int stop = visit(cookie, r);
                if (stop != 0) {
                    return stop;
                }
            }
            leaf_advance(&c, r);
        }
        TRY(rc);
    }
    return 0;
}

static int any_record(void* cookie, const struct sxfs3_dir_record* record) {
    (void)cookie;
    (void)record;
    return 1;
}

static int dir_is_empty(struct sxfs3_volume* v, struct dir* d) {
    const int rc = dir_each(v, d, any_record, NULL);
    TRY(rc);
    return rc == 0;
}

struct readdir_args {
    sxfs3_readdir_fn visit;
    void* cookie;
};

static int readdir_record(void* cookie, const struct sxfs3_dir_record* r) {
    struct readdir_args* a = (struct readdir_args*)cookie;
    char name[SXFS3_MAX_NAME + 1];
    memcpy(name, (const uint8_t*)r + SXFS3_DIR_RECORD_HEADER, r->name_length);
    name[r->name_length] = '\0';
    return a->visit(a->cookie, name, r->name_length, r->ino, r->type);
}

int sxfs3_readdir(struct sxfs3_volume* v, uint64_t ino, sxfs3_readdir_fn visit, void* cookie) {
    struct dir d;
    int rc = dir_open(v, ino, &d);
    if (rc == SXFS3_OK) {
        struct readdir_args a = {visit, cookie};
        rc = dir_each(v, &d, readdir_record, &a);
    }
    dir_close(&d);
    return rc;
}

int sxfs3_lookup_at(struct sxfs3_volume* v, uint64_t dir, const char* name, uint32_t length, uint64_t* ino,
                    uint8_t* type) {
    if (name == NULL || length == 0 || length > SXFS3_MAX_NAME) {
        return SXFS3_ERR_INVALID;
    }
    struct dir d;
    struct found f;
    int rc = dir_open(v, dir, &d);
    if (rc == SXFS3_OK) {
        rc = dir_find(v, &d, name, length, &f);
        if (rc == 0) {
            rc = SXFS3_ERR_NOT_FOUND;
        } else if (rc == 1) {
            if (ino != NULL) *ino = f.ino;
            if (type != NULL) *type = f.type;
            rc = SXFS3_OK;
        }
    }
    dir_close(&d);
    cache_trim(v);
    return rc;
}

/* --- Listing in (hash, name) order ------------------------------------------
 * A position is a name: the next entry is the smallest (hash, name) above
 * it. Neither a leaf split, nor the conversion to an index, nor a delete
 * changes the order of the names that stay, so a listing resumed at a name
 * sees each of them once. Leaves are visited in index order, one group at a
 * time: a leaf and the ones whose index entries continue its last hash. */

struct ordered {
    uint32_t hash;
    const struct sxfs3_dir_record* record;
};

static int key_order(uint32_t hash_a, const uint8_t* name_a, uint32_t length_a, uint32_t hash_b,
                     const uint8_t* name_b, uint32_t length_b) {
    if (hash_a != hash_b) {
        return hash_a < hash_b ? -1 : 1;
    }
    const uint32_t shorter = length_a < length_b ? length_a : length_b;
    const int bytes = memcmp(name_a, name_b, shorter);
    if (bytes != 0) {
        return bytes;
    }
    return length_a == length_b ? 0 : (length_a < length_b ? -1 : 1);
}

static int ordered_compare(const void* a, const void* b) {
    const struct ordered* x = (const struct ordered*)a;
    const struct ordered* y = (const struct ordered*)b;
    return key_order(x->hash, (const uint8_t*)x->record + SXFS3_DIR_RECORD_HEADER, x->record->name_length, y->hash,
                     (const uint8_t*)y->record + SXFS3_DIR_RECORD_HEADER, y->record->name_length);
}

struct listing {
    const uint8_t* after; /* NULL: from the start */
    uint32_t after_length;
    uint32_t after_hash;
    uint32_t seed; /* the crc of the volume's hash seed */
    struct ordered* items;
    size_t count;
    size_t capacity;
};

/* The records of one leaf that sort after the position, into the group. */
static int listing_collect(struct sxfs3_volume* v, struct dir* d, uint32_t logical, struct listing* l) {
    struct entry* leaf;
    TRY(dir_block(v, d, logical, SXFS3_KIND_DIR_LEAF, &leaf));
    struct leaf_cursor c = {LEAF_START, 0};
    const struct sxfs3_dir_record* r;
    int rc;
    while ((rc = leaf_next(leaf->data, &c, &r)) == 1) {
        if (r->ino != 0) {
            const uint8_t* name = (const uint8_t*)r + SXFS3_DIR_RECORD_HEADER;
            const uint32_t hash = sxfs3_crc32c(l->seed, name, r->name_length) & ~(uint32_t)SXFS3_HASH_CONTINUES;
            if (l->after == NULL ||
                key_order(hash, name, r->name_length, l->after_hash, l->after, l->after_length) > 0) {
                if (l->count == l->capacity) {
                    const size_t capacity = l->capacity == 0 ? 64 : l->capacity * 2;
                    struct ordered* grown = (struct ordered*)realloc(l->items, capacity * sizeof(*grown));
                    if (grown == NULL) {
                        return SXFS3_ERR_NO_MEMORY;
                    }
                    l->items = grown;
                    l->capacity = capacity;
                }
                l->items[l->count].hash = hash;
                l->items[l->count].record = r;
                ++l->count;
            }
        }
        leaf_advance(&c, r);
    }
    return rc;
}

/* Hands the group's names to `visit` in order. Nonzero: stop with it. */
static int listing_emit(struct listing* l, sxfs3_readdir_fn visit, void* cookie) {
    if (l->count > 1) {
        qsort(l->items, l->count, sizeof(*l->items), ordered_compare);
    }
    for (size_t i = 0; i < l->count; ++i) {
        const struct sxfs3_dir_record* r = l->items[i].record;
        char name[SXFS3_MAX_NAME + 1];
        memcpy(name, (const uint8_t*)r + SXFS3_DIR_RECORD_HEADER, r->name_length);
        name[r->name_length] = '\0';
        const int stop = visit(cookie, name, r->name_length, r->ino, r->type);
        if (stop != 0) {
            return stop;
        }
    }
    l->count = 0;
    return 0;
}

/* The leaves of an indexed directory in index order, from the group that
 * holds `hash` (or the first). */
struct leaf_walk {
    const struct sxfs3_dir_index* root;
    const struct sxfs3_dir_index* node; /* depth 1: the node of entry i */
    uint32_t i;
    uint32_t j;
};

static const struct sxfs3_dir_index_entry* walk_entry(const struct leaf_walk* w) {
    if (w->root->depth == 0) {
        return w->i < w->root->count ? &w->root->entries[w->i] : NULL;
    }
    return w->node != NULL && w->j < w->node->count ? &w->node->entries[w->j] : NULL;
}

static int walk_load_node(struct sxfs3_volume* v, struct dir* d, struct leaf_walk* w) {
    w->node = NULL;
    while (w->i < w->root->count) {
        struct entry* e;
        TRY(dir_block(v, d, w->root->entries[w->i].logical_block, SXFS3_KIND_DIR_INDEX, &e));
        const struct sxfs3_dir_index* y = (const struct sxfs3_dir_index*)e->data;
        if (y->depth != 0) {
            return SXFS3_ERR_CORRUPT;
        }
        if (w->j < y->count) {
            w->node = y;
            return SXFS3_OK;
        }
        ++w->i;
        w->j = 0;
    }
    return SXFS3_OK;
}

static int walk_advance(struct sxfs3_volume* v, struct dir* d, struct leaf_walk* w) {
    if (w->root->depth == 0) {
        ++w->i;
        return SXFS3_OK;
    }
    if (++w->j < w->node->count) {
        return SXFS3_OK;
    }
    ++w->i;
    w->j = 0;
    return walk_load_node(v, d, w);
}

static int listing_indexed(struct sxfs3_volume* v, struct dir* d, struct listing* l, sxfs3_readdir_fn visit,
                           void* cookie) {
    struct entry* root;
    TRY(dir_block(v, d, 0, SXFS3_KIND_DIR_INDEX, &root));
    struct leaf_walk w = {(const struct sxfs3_dir_index*)root->data, NULL, 0, 0};
    uint32_t last;
    if (l->after != NULL) {
        index_candidates(w.root, l->after_hash, &w.i, &last);
    }
    if (w.root->depth != 0) {
        if (l->after != NULL && w.i < w.root->count) {
            struct entry* e;
            TRY(dir_block(v, d, w.root->entries[w.i].logical_block, SXFS3_KIND_DIR_INDEX, &e));
            index_candidates((const struct sxfs3_dir_index*)e->data, l->after_hash, &w.j, &last);
        }
        TRY(walk_load_node(v, d, &w));
    }
    const struct sxfs3_dir_index_entry* entry = walk_entry(&w);
    while (entry != NULL) {
        TRY(listing_collect(v, d, entry->logical_block, l));
        TRY(walk_advance(v, d, &w));
        entry = walk_entry(&w);
        if (entry != NULL && (entry->hash & SXFS3_HASH_CONTINUES) != 0) {
            continue; /* the same group: its names sort with these */
        }
        const int stop = listing_emit(l, visit, cookie);
        if (stop != 0) {
            return stop;
        }
    }
    return listing_emit(l, visit, cookie);
}

int sxfs3_readdir_after(struct sxfs3_volume* v, uint64_t dir, const char* after, uint32_t after_length,
                        sxfs3_readdir_fn visit, void* cookie) {
    if (after != NULL && (after_length == 0 || after_length > SXFS3_MAX_NAME)) {
        return SXFS3_ERR_INVALID;
    }
    struct listing l;
    memset(&l, 0, sizeof(l));
    l.after = (const uint8_t*)after;
    l.after_length = after_length;
    l.seed = sxfs3_crc32c(0, SB(v)->hash_seed, sizeof(SB(v)->hash_seed));
    if (after != NULL) {
        l.after_hash = sxfs3_name_hash(SB(v), after, after_length);
    }
    struct dir d;
    int rc = dir_open(v, dir, &d);
    if (rc == SXFS3_OK && d.rec->size != 0) {
        if ((d.rec->flags & SXFS3_INODE_INDEXED) == 0) {
            rc = listing_collect(v, &d, 0, &l);
            if (rc == SXFS3_OK) {
                rc = listing_emit(&l, visit, cookie);
            }
        } else {
            rc = listing_indexed(v, &d, &l, visit, cookie);
        }
    }
    free(l.items);
    dir_close(&d);
    cache_trim(v);
    return rc;
}

/* ===================================================================== */
/* The consistency check                                                  */
/* ===================================================================== */

struct check {
    struct sxfs3_volume* v;
    struct sxfs3_check_report* report;
    uint8_t* claimed; /* a bit per block */
    uint64_t* queue;  /* directories still to walk */
    size_t queue_count;
    size_t queue_capacity;
};

static void check_claim(struct check* c, uint64_t block, uint64_t count) {
    const uint64_t total = SB(c->v)->total_blocks;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t b = block + i;
        if (b >= total) {
            ++c->report->bad;
            return;
        }
        if ((c->claimed[b / 8u] >> (b % 8u)) & 1u) {
            ++c->report->double_claimed;
        } else {
            c->claimed[b / 8u] |= (uint8_t)(1u << (b % 8u));
            ++c->report->claimed_blocks;
        }
    }
}

static int check_queue(struct check* c, uint64_t ino) {
    if (c->queue_count == c->queue_capacity) {
        const size_t capacity = c->queue_capacity == 0 ? 64 : c->queue_capacity * 2;
        uint64_t* grown = realloc(c->queue, capacity * sizeof(*grown));
        if (grown == NULL) {
            return SXFS3_ERR_NO_MEMORY;
        }
        c->queue = grown;
        c->queue_capacity = capacity;
    }
    c->queue[c->queue_count++] = ino;
    return SXFS3_OK;
}

/* Claims what one allocated inode owns and counts it. */
static int check_inode(struct check* c, uint64_t ino) {
    struct entry* e;
    struct sxfs3_inode* rec;
    if (inode_load(c->v, ino, &e, &rec) != SXFS3_OK) {
        ++c->report->bad;
        return SXFS3_OK;
    }
    struct sxfs3_check_report* r = c->report;
    ++r->inodes;
    const uint32_t type = sxfs3_mode_type(rec->mode);
    if (type == SXFS3_MODE_DIRECTORY) {
        ++r->directories;
    } else {
        ++r->files;
        if (rec->link_count != 0) {
            r->names_expected += rec->link_count;
        }
    }
    if (type == SXFS3_MODE_DIRECTORY && ino != SB(c->v)->root_ino) {
        r->names_expected += 1;
    }
    const uint64_t xattr = rec->xattr_block;
    struct elist list;
    const int rc = elist_load(c->v, ino, rec, &list);
    if (rc == SXFS3_ERR_NO_MEMORY) {
        return rc;
    }
    if (rc != SXFS3_OK) {
        ++r->bad;
        return SXFS3_OK;
    }
    for (size_t i = 0; i < list.node_count; ++i) {
        check_claim(c, list.nodes[i], 1);
    }
    for (size_t i = 0; i < list.count; ++i) {
        check_claim(c, list.v[i].physical, list.v[i].length);
    }
    elist_free(&list);
    if (xattr != 0) {
        check_claim(c, xattr, 1);
    }
    return SXFS3_OK;
}

static int check_record(void* cookie, const struct sxfs3_dir_record* record) {
    struct check* c = (struct check*)cookie;
    ++c->report->names;
    if (record->type == SXFS3_DT_DIRECTORY) {
        return check_queue(c, record->ino) == SXFS3_OK ? 0 : SXFS3_ERR_NO_MEMORY;
    }
    return 0;
}

int sxfs3_check(struct sxfs3_volume* v, struct sxfs3_check_report* report) {
    memset(report, 0, sizeof(*report));
    const struct sxfs3_superblock* sb = SB(v);
    struct check c = {v, report, NULL, NULL, 0, 0};
    report->total_blocks = sb->total_blocks;
    report->sequence = sb->sequence;
    c.claimed = calloc((size_t)(sb->total_blocks / 8u + 1u), 1);
    if (c.claimed == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    int rc = SXFS3_OK;

    /* The fixed metadata, as the format places it. */
    for (int i = 0; i < 2; ++i) {
        if (sb->backup_superblock[i] != 0) {
            check_claim(&c, sb->backup_superblock[i], i == 0 ? 1u + sb->gdt_blocks : 1u);
        }
    }
    check_claim(&c, 0, 1);
    check_claim(&c, sb->gdt_block, sb->gdt_blocks);
    check_claim(&c, sb->journal_block, sb->journal_blocks);

    /* Every allocated inode, through each group's chunk tables. */
    for (uint32_t g = 0; rc == SXFS3_OK && g < sb->group_count; ++g) {
        const struct sxfs3_group_desc* gd = GD(v, g);
        check_claim(&c, gd->block_bitmap, 1);
        uint64_t guard = 0;
        for (uint64_t table = gd->chunk_table; rc == SXFS3_OK && table != 0; ++guard) {
            struct entry* e;
            if (guard > sb->total_blocks || load_meta(v, table, SXFS3_KIND_CHUNK_TABLE, 0, &e) != SXFS3_OK) {
                ++report->bad;
                break;
            }
            check_claim(&c, table, 1);
            struct sxfs3_chunk_table ct;
            memcpy(&ct, e->data, sizeof(ct));
            if (ct.count > SXFS3_CHUNK_TABLE_ENTRIES) {
                ++report->bad;
                break;
            }
            for (uint32_t i = 0; rc == SXFS3_OK && i < ct.count; ++i) {
                const uint64_t first = (uint64_t)g * BPG + ct.entries[i].first_block;
                check_claim(&c, first, SXFS3_CHUNK_BLOCKS);
                for (uint32_t slot = 0; rc == SXFS3_OK && slot < SXFS3_CHUNK_INODES; ++slot) {
                    if ((ct.entries[i].free_mask >> slot) & 1u) {
                        continue;
                    }
                    rc = check_inode(&c, sxfs3_ino_of(first, slot));
                }
                /* Nothing is held across chunks: keep the cache bounded. */
                cache_trim(v);
            }
            table = ct.next;
        }
    }

    /* The orphan list: files unlinked while held, or a release in progress. */
    for (uint64_t ino = sb->orphan_head, guard = 0; rc == SXFS3_OK && ino != 0; ++guard) {
        struct entry* e;
        struct sxfs3_inode* rec;
        if (guard > report->inodes || inode_load(v, ino, &e, &rec) != SXFS3_OK || rec->link_count != 0) {
            ++report->bad;
            break;
        }
        ++report->orphans;
        ino = rec->parent;
    }

    /* Every name reachable from the root. */
    if (rc == SXFS3_OK) {
        rc = check_queue(&c, sb->root_ino);
    }
    for (size_t at = 0; rc == SXFS3_OK && at < c.queue_count; ++at) {
        if (at > report->inodes) {
            ++report->bad; /* a directory reached twice: a cycle */
            break;
        }
        struct dir d;
        int opened = dir_open(v, c.queue[at], &d);
        if (opened == SXFS3_OK) {
            opened = dir_each(v, &d, check_record, &c);
        }
        dir_close(&d);
        if (opened == SXFS3_ERR_NO_MEMORY) {
            rc = opened;
        } else if (opened != SXFS3_OK) {
            ++report->unreadable_dirs;
        }
        cache_trim(v);
    }
    if (report->names_expected > report->names) {
        report->unreachable = report->names_expected - report->names;
    }

    /* The bitmaps against what the inodes claim. */
    for (uint32_t g = 0; rc == SXFS3_OK && g < sb->group_count; ++g) {
        struct entry* e;
        if (group_bitmap(v, g, &e) != SXFS3_OK) {
            ++report->bad;
            continue;
        }
        const uint32_t blocks = sxfs3_group_blocks(sb->total_blocks, g);
        for (uint32_t i = 0; i < blocks; ++i) {
            const uint64_t b = (uint64_t)g * BPG + i;
            const int marked = (e->data[i / 8u] >> (i % 8u)) & 1u;
            const int claimed = (c.claimed[b / 8u] >> (b % 8u)) & 1u;
            if (marked) {
                ++report->used_blocks;
            }
            if (marked && !claimed) {
                ++report->leaked;
            } else if (!marked && claimed) {
                ++report->lost;
            }
        }
    }
    free(c.queue);
    free(c.claimed);
    return rc;
}

/* ===================================================================== */
/* Paths and the namespace                                                */
/* ===================================================================== */

/* The next component of `*path`, advancing it; 0 at the end. */
static int next_component(const char** path, const char** name, uint32_t* length) {
    const char* p = *path;
    while (*p == '/') {
        ++p;
    }
    if (*p == '\0') {
        *path = p;
        return 0;
    }
    const char* start = p;
    while (*p != '\0' && *p != '/') {
        ++p;
    }
    if ((size_t)(p - start) > SXFS3_MAX_NAME) {
        return SXFS3_ERR_TOO_LONG;
    }
    *name = start;
    *length = (uint32_t)(p - start);
    *path = p;
    if (!sxfs3_name_valid(start, *length)) {
        return SXFS3_ERR_INVALID;
    }
    return 1;
}

static int resolve(struct sxfs3_volume* v, const char* path, uint64_t* out) {
    uint64_t ino = SB(v)->root_ino;
    const char* name;
    uint32_t length;
    int rc;
    while ((rc = next_component(&path, &name, &length)) == 1) {
        struct dir d;
        rc = dir_open(v, ino, &d);
        struct found f;
        if (rc == SXFS3_OK) {
            rc = dir_find(v, &d, name, length, &f);
        }
        dir_close(&d);
        TRY(rc);
        if (rc == 0) {
            return SXFS3_ERR_NOT_FOUND;
        }
        ino = f.ino;
    }
    TRY(rc);
    *out = ino;
    return SXFS3_OK;
}

/* The directory holding the last component of `path`, and that component. */
static int resolve_parent(struct sxfs3_volume* v, const char* path, uint64_t* parent, const char** name,
                          uint32_t* length) {
    const char* end = path + strlen(path);
    while (end > path && end[-1] == '/') {
        --end;
    }
    const char* start = end;
    while (start > path && start[-1] != '/') {
        --start;
    }
    if (start == end) {
        return SXFS3_ERR_INVALID;
    }
    if ((size_t)(end - start) > SXFS3_MAX_NAME) {
        return SXFS3_ERR_TOO_LONG;
    }
    if (!sxfs3_name_valid(start, (uint32_t)(end - start))) {
        return SXFS3_ERR_INVALID;
    }
    char* prefix = malloc((size_t)(start - path) + 1u);
    if (prefix == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    memcpy(prefix, path, (size_t)(start - path));
    prefix[start - path] = '\0';
    const int rc = resolve(v, prefix, parent);
    free(prefix);
    *name = start;
    *length = (uint32_t)(end - start);
    return rc;
}

int sxfs3_lookup(struct sxfs3_volume* v, const char* path, uint64_t* ino) {
    const int rc = resolve(v, path, ino);
    cache_trim(v);
    return rc;
}

int sxfs3_stat(struct sxfs3_volume* v, uint64_t ino, struct sxfs3_stat* out) {
    struct entry* e;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &e, &rec));
    out->ino = ino;
    out->generation = rec->generation;
    out->mode = rec->mode;
    out->flags = rec->flags;
    out->link_count = rec->link_count;
    out->uid = rec->uid;
    out->gid = rec->gid;
    out->size = rec->size;
    out->allocated_blocks = rec->allocated_blocks;
    out->parent = rec->parent;
    out->mtime = rec->mtime;
    out->ctime = rec->ctime;
    out->atime = rec->atime;
    out->btime = rec->btime;
    out->mtime_ns = rec->mtime_ns;
    out->ctime_ns = rec->ctime_ns;
    out->atime_ns = rec->atime_ns;
    out->btime_ns = rec->btime_ns;
    return SXFS3_OK;
}

/* Inserts a name for a new inode into the directory `parent`. */
static int add_name(struct sxfs3_volume* v, uint64_t parent, const char* name, uint32_t length, uint64_t ino,
                    uint8_t type) {
    struct dir d;
    int rc = dir_open(v, parent, &d);
    struct found f;
    if (rc == SXFS3_OK) {
        rc = dir_find(v, &d, name, length, &f);
        if (rc == 1) {
            rc = SXFS3_ERR_EXISTS;
        }
    }
    if (rc == SXFS3_OK) {
        rc = dir_insert(v, &d, name, length, ino, type);
    }
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, d.ie);
    }
    if (rc == SXFS3_OK) {
        stamp(v, d.rec, 1);
    }
    dir_close(&d);
    return rc;
}

static int check_parent_free(struct sxfs3_volume* v, uint64_t parent, const char* name, uint32_t length) {
    struct dir d;
    int rc = dir_open(v, parent, &d);
    struct found f;
    if (rc == SXFS3_OK) {
        rc = dir_find(v, &d, name, length, &f);
        if (rc == 1) {
            rc = SXFS3_ERR_EXISTS;
        }
    }
    dir_close(&d);
    return rc;
}

static int make_node(struct sxfs3_volume* v, const char* path, uint16_t mode, uint32_t uid, uint32_t gid,
                     const char* target, size_t target_length, uint64_t* out) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    uint64_t parent;
    const char* name;
    uint32_t length;
    int rc = resolve_parent(v, path, &parent, &name, &length);
    if (rc == SXFS3_OK) {
        rc = check_parent_free(v, parent, name, length);
    }
    uint64_t ino = 0;
    struct entry* e = NULL;
    struct sxfs3_inode* rec = NULL;
    if (rc == SXFS3_OK) {
        rc = inode_alloc(v, ino_group(parent), mode, uid, gid, &ino, &e, &rec);
    }
    if (rc == SXFS3_OK) {
        rec->parent = parent;
        if (sxfs3_mode_type(mode) == SXFS3_MODE_DIRECTORY) {
            *(struct sxfs3_tree_header*)rec->data =
                (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, 0};
        } else if (sxfs3_mode_type(mode) == SXFS3_MODE_SYMLINK && target_length > SXFS3_INLINE_CAPACITY) {
            *(struct sxfs3_tree_header*)rec->data =
                (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, 0};
            struct elist list;
            memset(&list, 0, sizeof(list));
            rc = write_blocks(v, &list, ino_group(ino), 0, target_length, (const uint8_t*)target, 0);
            if (rc == SXFS3_OK) {
                rc = elist_store(v, ino, e, rec, &list);
            }
            elist_free(&list);
            rec->size = target_length;
        } else {
            rec->flags = SXFS3_INODE_INLINE;
            if (target != NULL) {
                memcpy(rec->data, target, target_length);
                rec->size = target_length;
            }
        }
    }
    if (rc == SXFS3_OK) {
        rc = add_name(v, parent, name, length, ino, sxfs3_dirent_type_of(mode));
    }
    if (rc == SXFS3_OK && out != NULL) {
        *out = ino;
    }
    return op_end(v, rc);
}

int sxfs3_create(struct sxfs3_volume* v, const char* path, uint16_t mode, uint32_t uid, uint32_t gid, uint64_t* ino) {
    return make_node(v, path, (uint16_t)(SXFS3_MODE_FILE | (mode & SXFS3_MODE_PERMISSIONS)), uid, gid, NULL, 0, ino);
}

int sxfs3_mkdir(struct sxfs3_volume* v, const char* path, uint16_t mode, uint32_t uid, uint32_t gid, uint64_t* ino) {
    return make_node(v, path, (uint16_t)(SXFS3_MODE_DIRECTORY | (mode & SXFS3_MODE_PERMISSIONS)), uid, gid, NULL, 0,
                     ino);
}

int sxfs3_symlink(struct sxfs3_volume* v, const char* path, const char* target, size_t target_length, uint32_t uid,
                  uint32_t gid, uint64_t* ino) {
    if (target_length == 0) {
        return SXFS3_ERR_INVALID;
    }
    if (target_length > SXFS3_MAX_SYMLINK_TARGET) {
        return SXFS3_ERR_TOO_LONG;
    }
    return make_node(v, path, (uint16_t)(SXFS3_MODE_SYMLINK | 0777u), uid, gid, target, target_length, ino);
}

/* ---- releasing inodes ---- */

static int orphan_remove(struct sxfs3_volume* v, uint64_t ino, uint64_t next) {
    struct sxfs3_superblock* sb = SB(v);
    if (sb->orphan_head == ino) {
        TRY(touch_sb(v));
        sb->orphan_head = next;
        return SXFS3_OK;
    }
    for (uint64_t at = sb->orphan_head, guard = 0; at != 0; ++guard) {
        if (guard > sb->used_inodes + 1u) {
            return SXFS3_ERR_CORRUPT;
        }
        struct entry* e;
        struct sxfs3_inode* rec;
        TRY(inode_load(v, at, &e, &rec));
        if (rec->parent == ino) {
            TRY(touch_inode(v, e));
            rec->parent = next;
            return SXFS3_OK;
        }
        at = rec->parent;
    }
    return SXFS3_ERR_CORRUPT;
}

/* Frees the xattr block, the inode, and takes it off the orphan list if it
 * is there. The extents must be gone. */
static int inode_finish(struct sxfs3_volume* v, uint64_t ino, int on_orphan_list) {
    struct entry* e;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &e, &rec));
    if (rec->xattr_block != 0) {
        TRY(free_blocks(v, rec->xattr_block, 1));
    }
    if (on_orphan_list) {
        TRY(orphan_remove(v, ino, rec->parent));
    }
    return inode_free(v, ino, e, rec);
}

/* Releases an inode on the orphan list over as many transactions as its
 * extents need. */
static int orphan_release(struct sxfs3_volume* v, uint64_t ino) {
    TRY(release_tail(v, ino, 0));
    return inode_finish(v, ino, 1);
}

/* An inode lost its last name: free it now when that fits one transaction,
 * otherwise through the orphan list. Must come after every other change of
 * the operation, since the orphan path commits. */
static int release_inode(struct sxfs3_volume* v, uint64_t ino) {
    struct entry* e;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &e, &rec));
    const struct sxfs3_tree_header* tree = (const struct sxfs3_tree_header*)rec->data;
    if ((rec->flags & SXFS3_INODE_INLINE) != 0 || tree->depth == 0) {
        if ((rec->flags & SXFS3_INODE_INLINE) == 0) {
            struct elist list;
            TRY(elist_load(v, ino, rec, &list));
            int rc = SXFS3_OK;
            for (size_t i = 0; i < list.count && rc == SXFS3_OK; ++i) {
                rc = free_blocks(v, list.v[i].physical, list.v[i].length);
            }
            elist_free(&list);
            TRY(rc);
        }
        return inode_finish(v, ino, 0);
    }
    TRY(touch_inode(v, e));
    TRY(touch_sb(v));
    rec->link_count = 0;
    rec->size = 0;
    rec->parent = SB(v)->orphan_head;
    SB(v)->orphan_head = ino;
    TRY(step(v, 1));
    return orphan_release(v, ino);
}

/* An inode lost its last name while its holder still has it open: it goes
 * on the orphan list with its contents, and sxfs3_release frees it. */
static int keep_orphan(struct sxfs3_volume* v, uint64_t ino) {
    struct entry* e;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &e, &rec));
    TRY(touch_inode(v, e));
    TRY(touch_sb(v));
    rec->link_count = 0;
    rec->parent = SB(v)->orphan_head;
    SB(v)->orphan_head = ino;
    stamp(v, rec, 0);
    return SXFS3_OK;
}

static int drop_link(struct sxfs3_volume* v, uint64_t ino) {
    struct entry* e;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &e, &rec));
    TRY(touch_inode(v, e));
    if (rec->link_count == 0) {
        return SXFS3_ERR_CORRUPT;
    }
    if (is_type(rec, SXFS3_MODE_DIRECTORY) || rec->link_count == 1) {
        rec->link_count = 1;
        if (!is_type(rec, SXFS3_MODE_DIRECTORY) && v->held != NULL && v->held(v->held_cookie, ino)) {
            return keep_orphan(v, ino);
        }
        return release_inode(v, ino);
    }
    rec->link_count -= 1;
    stamp(v, rec, 0);
    return SXFS3_OK;
}

int sxfs3_link(struct sxfs3_volume* v, const char* existing, const char* path) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    uint64_t ino;
    int rc = resolve(v, existing, &ino);
    struct entry* e;
    struct sxfs3_inode* rec;
    if (rc == SXFS3_OK) {
        rc = inode_load(v, ino, &e, &rec);
    }
    if (rc == SXFS3_OK && is_type(rec, SXFS3_MODE_DIRECTORY)) {
        rc = SXFS3_ERR_IS_DIR;
    }
    if (rc == SXFS3_OK && rec->link_count == UINT32_MAX) {
        rc = SXFS3_ERR_NO_SPACE;
    }
    uint64_t parent;
    const char* name;
    uint32_t length;
    if (rc == SXFS3_OK) {
        rc = resolve_parent(v, path, &parent, &name, &length);
    }
    if (rc == SXFS3_OK) {
        rc = add_name(v, parent, name, length, ino, sxfs3_dirent_type_of(rec->mode));
    }
    if (rc == SXFS3_OK) {
        rc = inode_load(v, ino, &e, &rec);
    }
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, e);
    }
    if (rc == SXFS3_OK) {
        rec->link_count += 1;
        stamp(v, rec, 0);
    }
    return op_end(v, rc);
}

static int remove_name(struct sxfs3_volume* v, const char* path, int directory) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    uint64_t parent;
    const char* name;
    uint32_t length;
    int rc = resolve_parent(v, path, &parent, &name, &length);
    struct dir d;
    memset(&d, 0, sizeof(d));
    struct found f;
    if (rc == SXFS3_OK) {
        rc = dir_open(v, parent, &d);
    }
    if (rc == SXFS3_OK) {
        rc = dir_find(v, &d, name, length, &f);
        if (rc == 0) {
            rc = SXFS3_ERR_NOT_FOUND;
        } else if (rc == 1) {
            rc = SXFS3_OK;
        }
    }
    if (rc == SXFS3_OK) {
        if (!directory && f.type == SXFS3_DT_DIRECTORY) {
            rc = SXFS3_ERR_IS_DIR;
        } else if (directory && f.type != SXFS3_DT_DIRECTORY) {
            rc = SXFS3_ERR_NOT_DIR;
        }
    }
    if (rc == SXFS3_OK && directory) {
        struct dir child;
        rc = dir_open(v, f.ino, &child);
        if (rc == SXFS3_OK) {
            rc = dir_is_empty(v, &child);
            rc = rc == 1 ? SXFS3_OK : rc == 0 ? SXFS3_ERR_NOT_EMPTY : rc;
        }
        dir_close(&child);
    }
    if (rc == SXFS3_OK) {
        rc = touch(v, f.leaf, K_META);
    }
    if (rc == SXFS3_OK) {
        leaf_remove(f.leaf->data, f.offset, f.previous);
        rc = touch_inode(v, d.ie);
    }
    if (rc == SXFS3_OK) {
        stamp(v, d.rec, 1);
    }
    dir_close(&d);
    if (rc == SXFS3_OK) {
        rc = drop_link(v, f.ino);
    }
    return op_end(v, rc);
}

int sxfs3_release(struct sxfs3_volume* v, uint64_t ino) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    struct entry* e;
    struct sxfs3_inode* rec;
    int rc = inode_load(v, ino, &e, &rec);
    if (rc == SXFS3_OK && rec->link_count != 0) {
        rc = SXFS3_ERR_INVALID;
    }
    if (rc == SXFS3_OK) {
        rc = orphan_release(v, ino);
    }
    return op_end(v, rc);
}

void sxfs3_set_holder(struct sxfs3_volume* v, int (*held)(void* cookie, uint64_t ino), void* cookie) {
    v->held = held;
    v->held_cookie = cookie;
}

void sxfs3_set_cache_budget(struct sxfs3_volume* v, size_t blocks) {
    v->cache_budget = blocks;
    cache_trim(v);
}

int sxfs3_unlink(struct sxfs3_volume* v, const char* path) {
    return remove_name(v, path, 0);
}

int sxfs3_rmdir(struct sxfs3_volume* v, const char* path) {
    return remove_name(v, path, 1);
}

static int lookup_in(struct sxfs3_volume* v, uint64_t parent, const char* name, uint32_t length, struct found* f) {
    struct dir d;
    int rc = dir_open(v, parent, &d);
    if (rc == SXFS3_OK) {
        rc = dir_find(v, &d, name, length, f);
    }
    dir_close(&d);
    return rc;
}

int sxfs3_rename(struct sxfs3_volume* v, const char* from, const char* to) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    uint64_t from_parent;
    uint64_t to_parent;
    const char* from_name;
    const char* to_name;
    uint32_t from_length;
    uint32_t to_length;
    int rc = resolve_parent(v, from, &from_parent, &from_name, &from_length);
    if (rc == SXFS3_OK) {
        rc = resolve_parent(v, to, &to_parent, &to_name, &to_length);
    }
    struct found source;
    if (rc == SXFS3_OK) {
        rc = lookup_in(v, from_parent, from_name, from_length, &source);
        rc = rc == 0 ? SXFS3_ERR_NOT_FOUND : rc == 1 ? SXFS3_OK : rc;
    }
    if (rc == SXFS3_OK && from_parent == to_parent && from_length == to_length &&
        memcmp(from_name, to_name, from_length) == 0) {
        return op_end(v, SXFS3_OK);
    }
    const int is_dir = rc == SXFS3_OK && source.type == SXFS3_DT_DIRECTORY;
    if (rc == SXFS3_OK && is_dir) {
        /* The target's parent must not be the source or under it. */
        for (uint64_t at = to_parent, guard = 0; rc == SXFS3_OK; ++guard) {
            if (at == source.ino) {
                rc = SXFS3_ERR_INVALID;
                break;
            }
            if (at == SB(v)->root_ino || guard > SB(v)->used_inodes) {
                break;
            }
            struct entry* e;
            struct sxfs3_inode* rec;
            rc = inode_load(v, at, &e, &rec);
            if (rc == SXFS3_OK) {
                at = rec->parent;
            }
        }
    }
    struct found target;
    int replace = 0;
    if (rc == SXFS3_OK) {
        rc = lookup_in(v, to_parent, to_name, to_length, &target);
        replace = rc == 1;
        rc = rc == 1 ? SXFS3_OK : rc;
    }
    if (rc == SXFS3_OK && replace) {
        if (target.ino == source.ino) {
            return op_end(v, SXFS3_OK);
        }
        if (is_dir && target.type != SXFS3_DT_DIRECTORY) {
            rc = SXFS3_ERR_NOT_DIR;
        } else if (!is_dir && target.type == SXFS3_DT_DIRECTORY) {
            rc = SXFS3_ERR_IS_DIR;
        } else if (is_dir) {
            struct dir child;
            rc = dir_open(v, target.ino, &child);
            if (rc == SXFS3_OK) {
                rc = dir_is_empty(v, &child);
                rc = rc == 1 ? SXFS3_OK : rc == 0 ? SXFS3_ERR_NOT_EMPTY : rc;
            }
            dir_close(&child);
        }
        if (rc == SXFS3_OK) {
            rc = touch(v, target.leaf, K_META);
        }
        if (rc == SXFS3_OK) {
            struct sxfs3_dir_record* r = (struct sxfs3_dir_record*)(target.leaf->data + target.offset);
            r->ino = source.ino;
            r->type = source.type;
        }
    } else if (rc == SXFS3_OK) {
        rc = add_name(v, to_parent, to_name, to_length, source.ino, source.type);
    }
    if (rc == SXFS3_OK) {
        struct dir d;
        rc = dir_open(v, from_parent, &d);
        if (rc == SXFS3_OK) {
            rc = dir_remove(v, &d, from_name, from_length);
        }
        if (rc == SXFS3_OK) {
            rc = touch_inode(v, d.ie);
        }
        if (rc == SXFS3_OK) {
            stamp(v, d.rec, 1);
        }
        dir_close(&d);
    }
    if (rc == SXFS3_OK && replace) {
        struct entry* e;
        struct sxfs3_inode* rec;
        rc = inode_load(v, to_parent, &e, &rec);
        if (rc == SXFS3_OK) {
            rc = touch_inode(v, e);
        }
        if (rc == SXFS3_OK) {
            stamp(v, rec, 1);
        }
    }
    if (rc == SXFS3_OK) {
        struct entry* e;
        struct sxfs3_inode* rec;
        rc = inode_load(v, source.ino, &e, &rec);
        if (rc == SXFS3_OK) {
            rc = touch_inode(v, e);
        }
        if (rc == SXFS3_OK) {
            if (is_dir || rec->parent == from_parent) {
                rec->parent = to_parent;
            }
            stamp(v, rec, 0);
        }
    }
    if (rc == SXFS3_OK && replace) {
        rc = drop_link(v, target.ino);
    }
    return op_end(v, rc);
}

int sxfs3_set_attr(struct sxfs3_volume* v, uint64_t ino, unsigned mask, const struct sxfs3_attr* attr) {
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    if (((mask & SXFS3_ATTR_MTIME) != 0 && attr->mtime_ns >= 1000000000u) ||
        ((mask & SXFS3_ATTR_ATIME) != 0 && attr->atime_ns >= 1000000000u)) {
        return SXFS3_ERR_INVALID;
    }
    op_begin(v);
    struct entry* e;
    struct sxfs3_inode* rec;
    int rc = inode_load(v, ino, &e, &rec);
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, e);
    }
    if (rc == SXFS3_OK) {
        if ((mask & SXFS3_ATTR_MODE) != 0) {
            rec->mode = (uint16_t)((rec->mode & SXFS3_MODE_TYPE_MASK) | (attr->mode & SXFS3_MODE_PERMISSIONS));
        }
        if ((mask & SXFS3_ATTR_UID) != 0) {
            rec->uid = attr->uid;
        }
        if ((mask & SXFS3_ATTR_GID) != 0) {
            rec->gid = attr->gid;
        }
        stamp(v, rec, 0);
        if ((mask & SXFS3_ATTR_MTIME) != 0) {
            rec->mtime = attr->mtime;
            rec->mtime_ns = attr->mtime_ns;
        }
        if ((mask & SXFS3_ATTR_ATIME) != 0) {
            rec->atime = attr->atime;
            rec->atime_ns = attr->atime_ns;
        }
    }
    return op_end(v, rc);
}

/* ===================================================================== */
/* Extended attributes                                                    */
/* ===================================================================== */

struct xattr_item {
    uint8_t name_space;
    uint8_t name_length;
    uint16_t value_length;
    const uint8_t* name;
    const uint8_t* value;
};

static uint32_t xattr_size(uint32_t name_length, uint32_t value_length) {
    return (SXFS3_XATTR_ENTRY_HEADER + name_length + value_length + 3u) & ~3u;
}

/* Parses the block into `items` (at most SXFS3_XATTR_AREA / 4). */
static int xattr_parse(const struct sxfs3_xattr_block* x, struct xattr_item* items, uint32_t* count) {
    if (x->used % 4u != 0 || x->used > SXFS3_XATTR_AREA) {
        return SXFS3_ERR_CORRUPT;
    }
    uint32_t at = 0;
    uint32_t n = 0;
    while (at < x->used) {
        if (x->used - at < SXFS3_XATTR_ENTRY_HEADER) {
            return SXFS3_ERR_CORRUPT;
        }
        struct xattr_item* item = &items[n];
        item->name_space = x->area[at];
        item->name_length = x->area[at + 1u];
        item->value_length = (uint16_t)(x->area[at + 2u] | (x->area[at + 3u] << 8));
        const uint32_t size = xattr_size(item->name_length, item->value_length);
        if (item->name_space < SXFS3_XATTR_NS_USER || item->name_space > SXFS3_XATTR_NS_WIN32 ||
            item->name_length == 0 || size > x->used - at) {
            return SXFS3_ERR_CORRUPT;
        }
        item->name = &x->area[at + SXFS3_XATTR_ENTRY_HEADER];
        item->value = item->name + item->name_length;
        at += size;
        ++n;
    }
    if (n != x->count) {
        return SXFS3_ERR_CORRUPT;
    }
    *count = n;
    return SXFS3_OK;
}

static int xattr_match(const struct xattr_item* item, uint8_t name_space, const char* name, size_t length) {
    return item->name_space == name_space && item->name_length == length && memcmp(item->name, name, length) == 0;
}

/* Rewrites the block from `items`, skipping index `skip`, plus one new item. */
static void xattr_build(struct sxfs3_xattr_block* out, const struct xattr_item* items, uint32_t count, uint32_t skip,
                        const struct xattr_item* extra) {
    uint8_t area[SXFS3_XATTR_AREA];
    uint32_t at = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i <= count; ++i) {
        const struct xattr_item* item = i < count ? &items[i] : extra;
        if ((i < count && i == skip) || item == NULL) {
            continue;
        }
        const uint32_t size = xattr_size(item->name_length, item->value_length);
        memset(area + at, 0, size);
        area[at] = item->name_space;
        area[at + 1u] = item->name_length;
        area[at + 2u] = (uint8_t)item->value_length;
        area[at + 3u] = (uint8_t)(item->value_length >> 8);
        memcpy(area + at + SXFS3_XATTR_ENTRY_HEADER, item->name, item->name_length);
        memcpy(area + at + SXFS3_XATTR_ENTRY_HEADER + item->name_length, item->value, item->value_length);
        at += size;
        ++n;
    }
    memset(out->area, 0, sizeof(out->area));
    memcpy(out->area, area, at);
    out->used = at;
    out->count = n;
}

static int xattr_args(uint8_t name_space, const char* name, size_t* length) {
    if (name_space < SXFS3_XATTR_NS_USER || name_space > SXFS3_XATTR_NS_WIN32 || name == NULL) {
        return SXFS3_ERR_INVALID;
    }
    *length = strlen(name);
    if (*length == 0) {
        return SXFS3_ERR_INVALID;
    }
    return *length > 255u ? SXFS3_ERR_TOO_LONG : SXFS3_OK;
}

int sxfs3_xattr_set(struct sxfs3_volume* v, uint64_t ino, uint8_t name_space, const char* name, const void* value,
                    size_t value_length) {
    size_t length;
    TRY(xattr_args(name_space, name, &length));
    if (value_length > 0xFFFFu) {
        return SXFS3_ERR_TOO_LONG;
    }
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    struct entry* ie;
    struct sxfs3_inode* rec;
    int rc = inode_load(v, ino, &ie, &rec);
    struct entry* xe = NULL;
    struct xattr_item* items = malloc((SXFS3_XATTR_AREA / 4u) * sizeof(*items));
    uint8_t* copy = malloc(BS);
    if (rc == SXFS3_OK && (items == NULL || copy == NULL)) {
        rc = SXFS3_ERR_NO_MEMORY;
    }
    uint32_t count = 0;
    if (rc == SXFS3_OK && rec->xattr_block != 0) {
        rc = load_meta(v, rec->xattr_block, SXFS3_KIND_XATTR, ino, &xe);
        if (rc == SXFS3_OK) {
            memcpy(copy, xe->data, BS);
            rc = xattr_parse((const struct sxfs3_xattr_block*)copy, items, &count);
        }
    }
    uint32_t skip = UINT32_MAX;
    uint32_t used = 0;
    for (uint32_t i = 0; rc == SXFS3_OK && i < count; ++i) {
        if (xattr_match(&items[i], name_space, name, length)) {
            skip = i;
        } else {
            used += xattr_size(items[i].name_length, items[i].value_length);
        }
    }
    if (rc == SXFS3_OK && used + xattr_size((uint32_t)length, (uint32_t)value_length) > SXFS3_XATTR_AREA) {
        rc = SXFS3_ERR_NO_SPACE;
    }
    if (rc == SXFS3_OK && xe == NULL) {
        uint64_t block;
        uint32_t got;
        rc = alloc_blocks(v, ino_group(ino), 1, 1, 1, &block, &got);
        if (rc == SXFS3_OK) {
            rc = fresh(v, block, K_META, &xe);
        }
        if (rc == SXFS3_OK) {
            *(struct sxfs3_block_header*)xe->data = (struct sxfs3_block_header){SXFS3_KIND_XATTR, 0, block, 0, ino};
            rc = touch_inode(v, ie);
        }
        if (rc == SXFS3_OK) {
            rec->xattr_block = block;
            rec->allocated_blocks += 1;
        }
    }
    if (rc == SXFS3_OK) {
        rc = touch(v, xe, K_META);
    }
    if (rc == SXFS3_OK) {
        const struct xattr_item extra = {name_space, (uint8_t)length, (uint16_t)value_length, (const uint8_t*)name,
                                         (const uint8_t*)value};
        xattr_build((struct sxfs3_xattr_block*)xe->data, items, count, skip, &extra);
        rc = touch_inode(v, ie);
    }
    if (rc == SXFS3_OK) {
        stamp(v, rec, 0);
    }
    free(items);
    free(copy);
    return op_end(v, rc);
}

int sxfs3_xattr_get(struct sxfs3_volume* v, uint64_t ino, uint8_t name_space, const char* name, void* value,
                    size_t capacity, size_t* value_length) {
    size_t length;
    TRY(xattr_args(name_space, name, &length));
    struct entry* ie;
    struct sxfs3_inode* rec;
    TRY(inode_load(v, ino, &ie, &rec));
    if (rec->xattr_block == 0) {
        return SXFS3_ERR_NOT_FOUND;
    }
    struct entry* xe;
    TRY(load_meta(v, rec->xattr_block, SXFS3_KIND_XATTR, ino, &xe));
    struct xattr_item* items = malloc((SXFS3_XATTR_AREA / 4u) * sizeof(*items));
    if (items == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    uint32_t count;
    int rc = xattr_parse((const struct sxfs3_xattr_block*)xe->data, items, &count);
    if (rc == SXFS3_OK) {
        rc = SXFS3_ERR_NOT_FOUND;
        for (uint32_t i = 0; i < count; ++i) {
            if (xattr_match(&items[i], name_space, name, length)) {
                *value_length = items[i].value_length;
                if (capacity < items[i].value_length) {
                    rc = SXFS3_ERR_TOO_LONG;
                } else {
                    memcpy(value, items[i].value, items[i].value_length);
                    rc = SXFS3_OK;
                }
                break;
            }
        }
    }
    free(items);
    return rc;
}

int sxfs3_xattr_remove(struct sxfs3_volume* v, uint64_t ino, uint8_t name_space, const char* name) {
    size_t length;
    TRY(xattr_args(name_space, name, &length));
    if (!v->writable) {
        return SXFS3_ERR_READ_ONLY;
    }
    op_begin(v);
    struct entry* ie;
    struct sxfs3_inode* rec;
    int rc = inode_load(v, ino, &ie, &rec);
    if (rc == SXFS3_OK && rec->xattr_block == 0) {
        rc = SXFS3_ERR_NOT_FOUND;
    }
    struct entry* xe = NULL;
    struct xattr_item* items = malloc((SXFS3_XATTR_AREA / 4u) * sizeof(*items));
    uint8_t* copy = malloc(BS);
    if (rc == SXFS3_OK && (items == NULL || copy == NULL)) {
        rc = SXFS3_ERR_NO_MEMORY;
    }
    uint32_t count = 0;
    if (rc == SXFS3_OK) {
        rc = load_meta(v, rec->xattr_block, SXFS3_KIND_XATTR, ino, &xe);
    }
    if (rc == SXFS3_OK) {
        memcpy(copy, xe->data, BS);
        rc = xattr_parse((const struct sxfs3_xattr_block*)copy, items, &count);
    }
    uint32_t skip = UINT32_MAX;
    for (uint32_t i = 0; rc == SXFS3_OK && i < count; ++i) {
        if (xattr_match(&items[i], name_space, name, length)) {
            skip = i;
        }
    }
    if (rc == SXFS3_OK && skip == UINT32_MAX) {
        rc = SXFS3_ERR_NOT_FOUND;
    }
    if (rc == SXFS3_OK && count == 1u) {
        rc = free_blocks(v, rec->xattr_block, 1);
        if (rc == SXFS3_OK) {
            rc = touch_inode(v, ie);
        }
        if (rc == SXFS3_OK) {
            rec->xattr_block = 0;
            rec->allocated_blocks -= 1;
        }
    } else if (rc == SXFS3_OK) {
        rc = touch(v, xe, K_META);
        if (rc == SXFS3_OK) {
            xattr_build((struct sxfs3_xattr_block*)xe->data, items, count, skip, NULL);
        }
    }
    if (rc == SXFS3_OK) {
        rc = touch_inode(v, ie);
    }
    if (rc == SXFS3_OK) {
        stamp(v, rec, 0);
    }
    free(items);
    free(copy);
    return op_end(v, rc);
}

/* ===================================================================== */
/* Volumes: mkfs, open, close                                             */
/* ===================================================================== */

static struct sxfs3_volume* volume_new(const struct sxfs3_backend* backend) {
    crc_init();
    struct sxfs3_volume* v = calloc(1, sizeof(*v));
    if (v == NULL) {
        return NULL;
    }
    v->io = *backend;
    v->bucket_count = 1024;
    v->buckets = calloc(v->bucket_count, sizeof(*v->buckets));
    v->op_gen = 1;
    v->cache_budget = CACHE_BUDGET;
    if (v->buckets == NULL) {
        free(v);
        return NULL;
    }
    return v;
}

static void volume_free(struct sxfs3_volume* v) {
    if (v == NULL) {
        return;
    }
    undo_drop(v);
    if (v->hold != NULL) {
        for (uint32_t g = 0; v->sb_entry != NULL && g < SB(v)->group_count; ++g) {
            free(v->hold[g]);
        }
    }
    for (size_t i = 0; i < v->bucket_count; ++i) {
        for (struct entry* e = v->buckets[i]; e != NULL;) {
            struct entry* next = e->next;
            free(e->data);
            free(e);
            e = next;
        }
    }
    free(v->hold);
    free(v->hint);
    free(v->bitmaps);
    free(v->gdt);
    free(v->buckets);
    free(v->tx);
    free(v->undo);
    free(v->tx_freed.v);
    free(v->ck_freed.v);
    free(v);
}

/* The per-group arrays, once the superblock is known. */
static int volume_groups(struct sxfs3_volume* v) {
    const struct sxfs3_superblock* sb = SB(v);
    v->gdt = calloc(sb->gdt_blocks, sizeof(*v->gdt));
    v->bitmaps = calloc(sb->group_count, sizeof(*v->bitmaps));
    v->hold = calloc(sb->group_count, sizeof(*v->hold));
    v->hint = calloc(sb->group_count, sizeof(*v->hint));
    if (v->gdt == NULL || v->bitmaps == NULL || v->hold == NULL || v->hint == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    return SXFS3_OK;
}

uint32_t sxfs3_default_journal_blocks(uint64_t total_blocks) {
    if (total_blocks >= 8u * BPG) {
        return 4096; /* 16 MiB */
    }
    if (total_blocks >= BPG) {
        return 1024;
    }
    const uint64_t blocks = total_blocks / 16u;
    return blocks < 256u ? 256u : (uint32_t)blocks;
}

static uint64_t bitmap_location(const struct sxfs3_superblock* sb, uint32_t group) {
    if (group == 0) {
        return sb->journal_block + sb->journal_blocks;
    }
    if (group == 1) {
        return (uint64_t)BPG + 1u + sb->gdt_blocks;
    }
    return (uint64_t)group * BPG;
}

static int mark_one(struct sxfs3_volume* v, uint64_t block) {
    return mark_range(v, (uint32_t)(block / BPG), (uint32_t)(block % BPG), 1);
}

static int write_backups(struct sxfs3_volume* v) {
    const struct sxfs3_superblock* sb = SB(v);
    uint8_t* block = calloc(1, BS);
    if (block == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    memcpy(block, sb, sizeof(*sb));
    int rc = SXFS3_OK;
    for (int i = 0; i < 2 && rc == SXFS3_OK; ++i) {
        if (sb->backup_superblock[i] != 0) {
            rc = io_write(v, sb->backup_superblock[i], 1, block);
        }
    }
    for (uint32_t i = 0; i < sb->gdt_blocks && rc == SXFS3_OK && sb->backup_superblock[0] != 0; ++i) {
        rc = io_write(v, sb->backup_superblock[0] + 1u + i, 1, v->gdt[i]->data);
    }
    free(block);
    return rc;
}

int sxfs3_mkfs(const struct sxfs3_backend* backend, const struct sxfs3_mkfs_options* options) {
    const uint64_t total = options->total_blocks;
    if (total < SXFS3_MIN_TOTAL_BLOCKS || total > (1ull << 48)) {
        return SXFS3_ERR_INVALID;
    }
    if (options->label != NULL && strlen(options->label) > 63u) {
        return SXFS3_ERR_TOO_LONG;
    }
    const uint32_t groups = sxfs3_group_count_for(total);
    const uint32_t gdt_blocks = sxfs3_gdt_blocks_for(groups);
    const uint32_t journal = options->journal_blocks != 0 ? options->journal_blocks : sxfs3_default_journal_blocks(total);
    const uint64_t group0 = sxfs3_group_blocks(total, 0);
    /* Superblock, GDT, journal, bitmap, the root's chunk and chunk table. */
    if (journal < SXFS3_MIN_JOURNAL_BLOCKS || 1u + gdt_blocks + (uint64_t)journal + 1u + 8u > group0) {
        return SXFS3_ERR_INVALID;
    }
    if (groups > 1 && sxfs3_group_blocks(total, groups - 1u) < 16u) {
        return SXFS3_ERR_INVALID; /* a last group too short for its own metadata */
    }
    struct sxfs3_volume* v = volume_new(backend);
    if (v == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    v->writable = 1;
    v->direct = 1;
    op_begin(v);
    int rc = fresh(v, 0, K_SB, &v->sb_entry);
    if (rc < 0) {
        op_end(v, rc);
        volume_free(v);
        return rc;
    }
    v->sb_entry->pinned = 1;
    struct sxfs3_superblock* sb = SB(v);
    memcpy(sb->magic, sxfs3_superblock_magic, 8);
    sb->version = SXFS3_VERSION;
    sb->block_size = BS;
    sb->blocks_per_group = BPG;
    sb->total_blocks = total;
    sb->free_blocks = total;
    sb->group_count = groups;
    sb->gdt_blocks = gdt_blocks;
    sb->gdt_block = 1;
    sb->journal_block = 1u + gdt_blocks;
    sb->journal_blocks = journal;
    sb->sequence = 1;
    memcpy(sb->uuid, options->uuid, 16);
    memcpy(sb->hash_seed, options->hash_seed, 16);
    if (options->label != NULL) {
        memcpy(sb->label, options->label, strlen(options->label));
    }
    uint32_t ns;
    sb->created = sb->last_mount = sb->last_write = (uint64_t)now(v, &ns);
    sb->inode_size = SXFS3_INODE_SIZE;
    sb->chunk_inodes = SXFS3_CHUNK_INODES;
    sb->max_name = SXFS3_MAX_NAME;
    sb->error_policy = SXFS3_ERRORS_READ_ONLY;
    sb->backup_superblock[0] = sxfs3_backup_location(total, 0);
    sb->backup_superblock[1] = sxfs3_backup_location(total, 1);
    v->seed = sxfs3_volume_seed(sb);
    v->next_sequence = 2;
    v->ring_head = 1;
    rc = volume_groups(v);
    for (uint32_t i = 0; rc == SXFS3_OK && i < gdt_blocks; ++i) {
        rc = fresh(v, 1u + i, K_GDT, &v->gdt[i]);
        if (rc == SXFS3_OK) {
            v->gdt[i]->pinned = 1;
        }
    }
    for (uint32_t g = 0; rc == SXFS3_OK && g < groups; ++g) {
        const uint64_t location = bitmap_location(sb, g);
        struct entry* e;
        rc = fresh(v, location, K_BITMAP, &e);
        if (rc == SXFS3_OK) {
            e->pinned = 1;
            e->group = g;
            v->bitmaps[g] = e;
            GD(v, g)->block_bitmap = location;
            const uint32_t blocks = sxfs3_group_blocks(total, g);
            GD(v, g)->free_blocks = blocks;
            for (uint32_t i = blocks; i < BPG; ++i) {
                bit_put(e->data, i, 1);
            }
        }
    }
    if (rc == SXFS3_OK) {
        rc = mark_one(v, 0);
    }
    for (uint32_t i = 0; rc == SXFS3_OK && i < gdt_blocks; ++i) {
        rc = mark_one(v, 1u + i);
    }
    if (rc == SXFS3_OK) {
        rc = mark_range(v, 0, (uint32_t)sb->journal_block, journal);
    }
    for (uint32_t g = 0; rc == SXFS3_OK && g < groups; ++g) {
        rc = mark_one(v, bitmap_location(sb, g));
    }
    for (uint32_t i = 0; rc == SXFS3_OK && sb->backup_superblock[0] != 0 && i <= gdt_blocks; ++i) {
        rc = mark_one(v, sb->backup_superblock[0] + i);
    }
    if (rc == SXFS3_OK) {
        rc = mark_one(v, sb->backup_superblock[1]);
    }
    struct entry* e;
    if (rc == SXFS3_OK) {
        rc = fresh(v, sb->journal_block, K_RAW, &e);
    }
    if (rc == SXFS3_OK) {
        struct sxfs3_journal_superblock* js = (struct sxfs3_journal_superblock*)e->data;
        js->header = (struct sxfs3_block_header){SXFS3_KIND_JOURNAL_SB, 0, sb->journal_block, 1, 0};
        js->first_sequence = 2;
        js->first_block = 1;
        js->blocks = journal;
        js->header.checksum = block_checksum(v->seed, e->data);
        rc = fresh(v, sb->journal_block + 1u, K_RAW, &e); /* where replay starts: nothing */
    }
    uint64_t root = 0;
    struct sxfs3_inode* rec = NULL;
    if (rc == SXFS3_OK) {
        const uint16_t mode = options->root_mode != 0 ? options->root_mode : 0755u;
        rc = inode_alloc(v, 0, (uint16_t)(SXFS3_MODE_DIRECTORY | (mode & SXFS3_MODE_PERMISSIONS)), options->root_uid,
                         options->root_gid, &root, &e, &rec);
    }
    if (rc == SXFS3_OK) {
        rec->parent = root;
        *(struct sxfs3_tree_header*)rec->data = (struct sxfs3_tree_header){SXFS3_TREE_MAGIC, 0, SXFS3_ROOT_EXTENTS, 0};
        sb->root_ino = root;
        rc = touch_sb(v);
    }
    /* Seal and write everything but the superblock, an ordering point, then
     * the superblock and its backups. */
    if (rc == SXFS3_OK) {
        rc = commit(v);
    }
    if (rc == SXFS3_OK) {
        rc = io_flush(v);
    }
    if (rc == SXFS3_OK) {
        rc = io_write(v, 0, 1, v->sb_entry->data);
    }
    if (rc == SXFS3_OK) {
        rc = write_backups(v);
    }
    if (rc == SXFS3_OK) {
        rc = io_flush(v);
    }
    v->op_depth = 0;
    volume_free(v);
    return rc;
}

/* Replays the journal: each committed transaction's payload goes home when
 * writable, into the cache (pinned) when not. */
static int replay(struct sxfs3_volume* v, uint32_t* replayed) {
    const struct sxfs3_superblock* sb = SB(v);
    const uint64_t jb = sb->journal_block;
    const uint32_t jn = sb->journal_blocks;
    uint8_t* jsb = malloc(BS);
    uint8_t* block = malloc(BS);
    uint8_t* payload = malloc(BS);
    if (jsb == NULL || block == NULL || payload == NULL) {
        free(jsb);
        free(block);
        free(payload);
        return SXFS3_ERR_NO_MEMORY;
    }
    int rc = io_read(v, jb, 1, jsb);
    const struct sxfs3_journal_superblock* js = (const struct sxfs3_journal_superblock*)jsb;
    if (rc == SXFS3_OK && (!sxfs3_block_valid(v->seed, jsb, SXFS3_KIND_JOURNAL_SB, jb, 0) || js->blocks != jn ||
                           js->first_block < 1 || js->first_block >= jn)) {
        rc = SXFS3_ERR_REFUSED;
    }
    uint64_t* tags = NULL;
    uint32_t* where = NULL;
    size_t capacity = 0;
    uint32_t position = rc == SXFS3_OK ? js->first_block : 1;
    uint64_t sequence = rc == SXFS3_OK ? js->first_sequence : 0;
    uint32_t used = 0;
    *replayed = 0;
    while (rc == SXFS3_OK) {
        size_t count = 0;
        uint32_t cursor = position;
        uint32_t scanned = 0;
        uint32_t sum = v->seed;
        int committed = 0;
        for (;;) {
            if ((rc = io_read(v, jb + cursor, 1, block)) < 0) {
                break;
            }
            const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)block;
            if (header->sequence != sequence) {
                break;
            }
            if (sxfs3_block_valid(v->seed, block, SXFS3_KIND_JOURNAL_DESC, jb + cursor, 0)) {
                const struct sxfs3_journal_descriptor* d = (const struct sxfs3_journal_descriptor*)block;
                if (d->count == 0 || d->count > SXFS3_JOURNAL_DESC_TAGS) {
                    break;
                }
                if (count + d->count > capacity) {
                    capacity = (count + d->count) * 2u;
                    uint64_t* t = realloc(tags, capacity * sizeof(*tags));
                    uint32_t* w = realloc(where, capacity * sizeof(*where));
                    if (t != NULL) {
                        tags = t;
                    }
                    if (w != NULL) {
                        where = w;
                    }
                    if (t == NULL || w == NULL) {
                        rc = SXFS3_ERR_NO_MEMORY;
                        break;
                    }
                }
                sum = crc(sum, block, BS);
                int bad = 0;
                const uint32_t tag_count = d->count;
                uint64_t local[SXFS3_JOURNAL_DESC_TAGS];
                memcpy(local, d->tags, tag_count * sizeof(local[0]));
                for (uint32_t i = 0; i < tag_count && rc == SXFS3_OK; ++i) {
                    if (local[i] >= sb->total_blocks || (local[i] >= jb && local[i] < jb + jn)) {
                        bad = 1;
                    }
                    cursor = cursor + 1u == jn ? 1u : cursor + 1u;
                    ++scanned;
                    tags[count] = local[i];
                    where[count] = cursor;
                    ++count;
                    rc = io_read(v, jb + cursor, 1, payload);
                    sum = crc(sum, payload, BS);
                }
                if (bad || rc < 0) {
                    break;
                }
                cursor = cursor + 1u == jn ? 1u : cursor + 1u;
                if (++scanned >= jn) {
                    break;
                }
                continue;
            }
            if (count > 0 && sxfs3_block_valid(v->seed, block, SXFS3_KIND_JOURNAL_COMMIT, jb + cursor, 0)) {
                const struct sxfs3_journal_commit* c = (const struct sxfs3_journal_commit*)block;
                committed = c->sequence == sequence && c->checksum == sum;
            }
            break;
        }
        if (rc < 0 || !committed) {
            break;
        }
        for (size_t i = 0; i < count && rc == SXFS3_OK; ++i) {
            rc = io_read(v, jb + where[i], 1, payload);
            if (rc == SXFS3_OK && v->writable) {
                rc = io_write(v, tags[i], 1, payload);
            }
            if (rc == SXFS3_OK) {
                struct entry* e = cache_find(v, tags[i]);
                if (e == NULL) {
                    rc = cache_insert(v, tags[i], &e);
                }
                if (rc == SXFS3_OK) {
                    memcpy(e->data, payload, BS);
                    e->verified = 0;
                    e->pinned = e->pinned || !v->writable;
                }
            }
        }
        ++*replayed;
        ++sequence;
        used += scanned + 1u;
        position = cursor + 1u == jn ? 1u : cursor + 1u;
    }
    free(tags);
    free(where);
    free(jsb);
    free(block);
    free(payload);
    v->next_sequence = sequence;
    v->ring_head = position;
    v->ring_used = used;
    return rc;
}

int sxfs3_open(const struct sxfs3_backend* backend, unsigned flags, struct sxfs3_volume** out,
               struct sxfs3_open_report* report) {
    *out = NULL;
    struct sxfs3_open_report local;
    if (report == NULL) {
        report = &local;
    }
    memset(report, 0, sizeof(*report));
    struct sxfs3_volume* v = volume_new(backend);
    if (v == NULL) {
        return SXFS3_ERR_NO_MEMORY;
    }
    v->writable = (flags & SXFS3_OPEN_WRITE) != 0;
    struct entry* e;
    int rc = cache_insert(v, 0, &e);
    if (rc == SXFS3_OK) {
        v->sb_entry = e;
        e->pinned = 1;
        e->kind = K_SB;
        rc = io_read(v, 0, 1, e->data);
    }
    enum sxfs3_mount_class mount = SXFS3_MOUNT_REFUSED;
    if (rc == SXFS3_OK) {
        mount = sxfs3_superblock_class(SB(v));
        rc = mount == SXFS3_MOUNT_REFUSED ? SXFS3_ERR_REFUSED : SXFS3_OK;
    }
    if (rc == SXFS3_OK) {
        report->was_clean = (SB(v)->flags & SXFS3_FLAG_CLEAN) != 0;
        v->seed = sxfs3_volume_seed(SB(v));
        if (mount == SXFS3_MOUNT_READ_ONLY && v->writable) {
            rc = SXFS3_ERR_READ_ONLY;
        }
    }
    if (rc == SXFS3_OK) {
        rc = replay(v, &report->replayed);
    }
    if (rc == SXFS3_OK) {
        mount = sxfs3_superblock_class(SB(v));
        if (mount == SXFS3_MOUNT_REFUSED) {
            rc = SXFS3_ERR_REFUSED;
        } else if (mount == SXFS3_MOUNT_READ_ONLY && v->writable) {
            rc = SXFS3_ERR_READ_ONLY;
        }
        v->seed = sxfs3_volume_seed(SB(v));
    }
    if (rc == SXFS3_OK) {
        rc = volume_groups(v);
    }
    for (uint32_t i = 0; rc == SXFS3_OK && i < SB(v)->gdt_blocks; ++i) {
        rc = load(v, SB(v)->gdt_block + i, &v->gdt[i]);
        if (rc == SXFS3_OK) {
            v->gdt[i]->pinned = 1;
            v->gdt[i]->kind = K_GDT;
        }
    }
    for (uint32_t g = 0; rc == SXFS3_OK && g < SB(v)->group_count; ++g) {
        if (!sxfs3_group_desc_valid(SB(v), g, GD(v, g))) {
            rc = SXFS3_ERR_REFUSED;
            break;
        }
        rc = group_bitmap(v, g, &e);
        if (rc == SXFS3_OK && GD(v, g)->bitmap_checksum != crc(v->seed, e->data, BS)) {
            rc = SXFS3_ERR_REFUSED;
        }
    }
    if (rc == SXFS3_OK && v->writable) {
        rc = io_flush(v);
        if (rc == SXFS3_OK && report->replayed > 0) {
            rc = checkpoint(v);
        }
        while (rc == SXFS3_OK && SB(v)->orphan_head != 0) {
            const uint64_t ino = SB(v)->orphan_head;
            struct sxfs3_inode* rec;
            rc = inode_load(v, ino, &e, &rec);
            if (rc == SXFS3_OK && rec->link_count != 0) {
                rc = SXFS3_ERR_CORRUPT;
            }
            if (rc == SXFS3_OK) {
                op_begin(v);
                rc = op_end(v, orphan_release(v, ino));
                ++report->orphans_freed;
            }
        }
        if (rc == SXFS3_OK) {
            op_begin(v);
            int step_rc = touch_sb(v);
            if (step_rc == SXFS3_OK) {
                uint32_t ns;
                SB(v)->flags &= ~SXFS3_FLAG_CLEAN;
                SB(v)->last_mount = (uint64_t)now(v, &ns);
            }
            rc = op_end(v, step_rc);
        }
    }
    if (rc < 0) {
        volume_free(v);
        return rc;
    }
    *out = v;
    return SXFS3_OK;
}

int sxfs3_batch_begin(struct sxfs3_volume* v) {
    if (v->batch) {
        return SXFS3_ERR_INVALID;
    }
    v->batch = 1;
    return SXFS3_OK;
}

int sxfs3_batch_end(struct sxfs3_volume* v) {
    if (!v->batch) {
        return SXFS3_ERR_INVALID;
    }
    v->batch = 0;
    const int rc = commit(v);
    cache_trim(v);
    return rc;
}

int sxfs3_sync(struct sxfs3_volume* v) {
    if (!v->writable) {
        return SXFS3_OK;
    }
    TRY(commit(v));
    /* Nothing left to replay: the volume is marked clean, as a close leaves
     * it, until the next change commits. */
    if ((SB(v)->flags & SXFS3_FLAG_CLEAN) == 0) {
        op_begin(v);
        int rc = touch_sb(v);
        if (rc == SXFS3_OK) {
            SB(v)->flags |= SXFS3_FLAG_CLEAN;
        }
        v->marking_clean = 1;
        rc = op_end(v, rc);
        if (rc == SXFS3_OK) {
            rc = commit(v); /* inside a batch op_end leaves it pending */
        }
        v->marking_clean = 0;
        TRY(rc);
    }
    return checkpoint(v);
}

int sxfs3_close(struct sxfs3_volume* v) {
    int rc = SXFS3_OK;
    if (v->writable && !v->failed) {
        v->batch = 0;
        rc = commit(v);
        if (rc == SXFS3_OK) {
            op_begin(v);
            int step_rc = touch_sb(v);
            if (step_rc == SXFS3_OK) {
                SB(v)->flags |= SXFS3_FLAG_CLEAN;
            }
            v->marking_clean = 1;
            rc = op_end(v, step_rc);
            v->marking_clean = 0;
        }
        if (rc == SXFS3_OK) {
            rc = checkpoint(v);
        }
        if (rc == SXFS3_OK) {
            rc = write_backups(v);
        }
        if (rc == SXFS3_OK) {
            rc = io_flush(v);
        }
    } else if (v->writable) {
        rc = SXFS3_ERR_IO;
    }
    volume_free(v);
    return rc;
}

void sxfs3_set_first_fit(struct sxfs3_volume* v, int first_fit) {
    v->first_fit = first_fit;
}

const struct sxfs3_superblock* sxfs3_superblock(const struct sxfs3_volume* v) {
    return SB(v);
}

uint64_t sxfs3_root(const struct sxfs3_volume* v) {
    return SB(v)->root_ino;
}
