/*
 * sxfs3_format.h -- the SxFS v3 on-disk format.
 *
 * The single source of the v3 layout for everything that reads or writes a
 * v3 volume: structures, constants, checksums and the checks each structure
 * passes on its own. The specification is docs/fs/SXFS_V3_FORMAT.md; this
 * header follows it, and where the two disagree the document is right until
 * it is changed.
 *
 * Freestanding on purpose, like sxfs_format.h: <stdint.h> and <stddef.h>
 * only, C and C++. It can be included next to sxfs_format.h (every name here
 * carries the sxfs3_ / SXFS3_ prefix).
 *
 * Every on-disk integer is little-endian. The structures are naturally
 * aligned with explicit reserved fields and are checked by the static
 * assertions below; the readers in the tree run on little-endian machines and
 * read them in place.
 *
 * What lives here is per structure: whether a superblock, a descriptor, a
 * block header, an inode, a tree node or a directory record is well formed by
 * itself. Whether the volume as a whole is consistent (every claim marked,
 * every name reaching an inode, link counts) needs the whole volume and is
 * the walker's (tests/host/sxfs3_fixture_test.c, later libsxfs).
 */
#ifndef SXFS_SXFS3_FORMAT_H
#define SXFS_SXFS3_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define SXFS3_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define SXFS3_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* --- Version, geometry and limits ----------------------------------------- */

#define SXFS3_VERSION 3u
#define SXFS3_BLOCK_SIZE 4096u
#define SXFS3_BLOCKS_PER_GROUP 32768u /* bits in one bitmap block */
#define SXFS3_GROUP_DESC_SIZE 64u
#define SXFS3_GROUP_DESCS_PER_BLOCK (SXFS3_BLOCK_SIZE / SXFS3_GROUP_DESC_SIZE)
#define SXFS3_SUPERBLOCK_SIZE 512u
#define SXFS3_INODE_SIZE 256u
#define SXFS3_CHUNK_INODES 64u
#define SXFS3_CHUNK_BLOCKS 4u /* 64 inodes x 256 bytes = 16 KiB */
#define SXFS3_INODES_PER_BLOCK (SXFS3_BLOCK_SIZE / SXFS3_INODE_SIZE)
#define SXFS3_MAX_NAME 255u
#define SXFS3_MAX_SYMLINK_TARGET 4095u
#define SXFS3_INLINE_CAPACITY 128u
#define SXFS3_MIN_TOTAL_BLOCKS 4096u /* 16 MiB */
#define SXFS3_MIN_JOURNAL_BLOCKS 64u

/* superblock.flags */
#define SXFS3_FLAG_CLEAN 1u
#define SXFS3_FLAG_ERRORS 2u
#define SXFS3_KNOWN_FLAGS (SXFS3_FLAG_CLEAN | SXFS3_FLAG_ERRORS)

/* superblock.error_policy */
#define SXFS3_ERRORS_READ_ONLY 0u
#define SXFS3_ERRORS_CONTINUE 1u
#define SXFS3_ERRORS_STOP 2u

/* Feature bits this code knows. The baseline sets none: everything in the
 * specification is mandatory. A reader compares each mask against these. */
#define SXFS3_KNOWN_COMPAT 0ull
#define SXFS3_KNOWN_RO_COMPAT 0ull
#define SXFS3_KNOWN_INCOMPAT 0ull

/* Block kinds: the first four bytes of a metadata block, as ASCII. */
#define SXFS3_KIND(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define SXFS3_KIND_CHUNK_TABLE SXFS3_KIND('S', 'X', '3', 'C')
#define SXFS3_KIND_EXTENT_NODE SXFS3_KIND('S', 'X', '3', 'E')
#define SXFS3_KIND_DIR_LEAF SXFS3_KIND('S', 'X', '3', 'D')
#define SXFS3_KIND_DIR_INDEX SXFS3_KIND('S', 'X', '3', 'I')
#define SXFS3_KIND_XATTR SXFS3_KIND('S', 'X', '3', 'X')
#define SXFS3_KIND_JOURNAL_SB SXFS3_KIND('S', 'X', '3', 'J')
#define SXFS3_KIND_JOURNAL_DESC SXFS3_KIND('S', 'X', '3', 'T')
#define SXFS3_KIND_JOURNAL_COMMIT SXFS3_KIND('S', 'X', '3', 'K')

/* Inode mode: POSIX type bits plus permissions. */
#define SXFS3_MODE_TYPE_MASK 0170000u
#define SXFS3_MODE_FILE 0100000u
#define SXFS3_MODE_DIRECTORY 0040000u
#define SXFS3_MODE_SYMLINK 0120000u
#define SXFS3_MODE_PERMISSIONS 07777u

/* inode.flags */
#define SXFS3_INODE_INLINE 1u
#define SXFS3_INODE_INDEXED 2u
#define SXFS3_KNOWN_INODE_FLAGS (SXFS3_INODE_INLINE | SXFS3_INODE_INDEXED)

/* Directory record types: the inode's type, so a listing needs no inode. */
#define SXFS3_DT_FILE 1u
#define SXFS3_DT_DIRECTORY 2u
#define SXFS3_DT_SYMLINK 3u

/* Extent tree */
#define SXFS3_TREE_MAGIC 0x3358u
#define SXFS3_TREE_MAX_DEPTH 4u
#define SXFS3_EXTENT_SIZE 24u
#define SXFS3_ROOT_EXTENTS 5u   /* (128 - 8) / 24 */
#define SXFS3_NODE_EXTENTS 169u /* (4096 - 32 - 8) / 24 */
#define SXFS3_EXTENT_UNWRITTEN 1u
#define SXFS3_KNOWN_EXTENT_FLAGS SXFS3_EXTENT_UNWRITTEN

/* Directories */
#define SXFS3_DIR_RECORD_HEADER 12u
#define SXFS3_DIR_INDEX_ENTRIES 507u /* (4096 - 32 - 8) / 8 */
#define SXFS3_DIR_INDEX_MAX_DEPTH 1u
#define SXFS3_HASH_CONTINUES 1u /* low bit of an index entry's hash */

/* Chunk tables, journal, extended attributes */
#define SXFS3_CHUNK_TABLE_ENTRIES 253u   /* (4096 - 32 - 16) / 16 */
#define SXFS3_JOURNAL_DESC_TAGS 507u     /* (4096 - 32 - 8) / 8 */
#define SXFS3_XATTR_ENTRY_HEADER 4u
#define SXFS3_XATTR_AREA (SXFS3_BLOCK_SIZE - 32u - 8u)
#define SXFS3_XATTR_NS_USER 1u
#define SXFS3_XATTR_NS_SYSTEM 2u
#define SXFS3_XATTR_NS_WIN32 3u

static const char sxfs3_superblock_magic[8] = {'S', 'X', 'F', 'S', '\0', '\0', '\0', '\0'};

/* --- On-disk structures --------------------------------------------------- */

struct sxfs3_superblock {
    char magic[8];
    uint32_t version;
    uint32_t checksum;
    uint64_t compat;
    uint64_t ro_compat;
    uint64_t incompat;
    uint32_t block_size;
    uint32_t blocks_per_group;
    uint64_t total_blocks;
    uint64_t free_blocks; /* advisory */
    uint32_t group_count;
    uint32_t gdt_blocks;
    uint64_t gdt_block;
    uint64_t journal_block;
    uint32_t journal_blocks;
    uint32_t flags;
    uint64_t root_ino;
    uint64_t orphan_head;
    uint64_t sequence;
    uint8_t uuid[16];
    uint8_t hash_seed[16];
    char label[64];
    uint64_t created;
    uint64_t last_mount;
    uint64_t last_write;
    uint32_t inode_size;
    uint32_t chunk_inodes;
    uint32_t max_name;
    uint32_t error_policy;
    uint64_t used_inodes; /* advisory */
    uint64_t backup_superblock[2];
    uint8_t reserved[232];
};

struct sxfs3_group_desc {
    uint64_t block_bitmap;
    uint64_t chunk_table;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t chunk_count;
    uint32_t largest_free_run;
    uint32_t flags;
    uint32_t bitmap_checksum;
    uint8_t reserved[20];
    uint32_t checksum;
};

/* The first 32 bytes of every metadata block except the superblock, the
 * GDT, bitmaps and inode chunks. */
struct sxfs3_block_header {
    uint32_t magic;
    uint32_t checksum;
    uint64_t block;
    uint64_t sequence;
    uint64_t owner;
};

struct sxfs3_inode {
    uint32_t checksum;
    uint16_t mode;
    uint16_t flags;
    uint64_t ino;
    uint32_t generation;
    uint32_t link_count;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint64_t allocated_blocks;
    int64_t mtime;
    uint32_t mtime_ns;
    uint32_t ctime_ns;
    int64_t ctime;
    int64_t atime;
    uint32_t atime_ns;
    uint32_t btime_ns;
    int64_t btime;
    uint64_t parent; /* next orphan while link_count is 0 */
    uint64_t xattr_block;
    uint8_t reserved[16];
    uint8_t data[SXFS3_INLINE_CAPACITY];
};

struct sxfs3_tree_header {
    uint16_t magic;
    uint16_t count;
    uint16_t capacity;
    uint16_t depth;
};

struct sxfs3_extent {
    uint64_t logical;
    uint64_t physical;
    uint32_t length;
    uint32_t flags;
};

struct sxfs3_extent_index {
    uint64_t logical;
    uint64_t child;
    uint64_t reserved;
};

struct sxfs3_extent_node {
    struct sxfs3_block_header header;
    struct sxfs3_tree_header tree;
    struct sxfs3_extent entries[SXFS3_NODE_EXTENTS]; /* or sxfs3_extent_index */
};

struct sxfs3_chunk_entry {
    uint32_t first_block; /* relative to the group */
    uint32_t reserved;
    uint64_t free_mask;
};

struct sxfs3_chunk_table {
    struct sxfs3_block_header header;
    uint64_t next;
    uint32_t count;
    uint32_t reserved;
    struct sxfs3_chunk_entry entries[SXFS3_CHUNK_TABLE_ENTRIES];
};

struct sxfs3_dir_record {
    uint64_t ino;
    uint16_t record_length;
    uint8_t name_length;
    uint8_t type;
    /* name follows, padded with zeros to record_length */
};

struct sxfs3_dir_index_entry {
    uint32_t hash;
    uint32_t logical_block;
};

struct sxfs3_dir_index {
    struct sxfs3_block_header header;
    uint16_t count;
    uint16_t capacity;
    uint8_t depth;
    uint8_t reserved[3];
    struct sxfs3_dir_index_entry entries[SXFS3_DIR_INDEX_ENTRIES];
};

struct sxfs3_xattr_block {
    struct sxfs3_block_header header;
    uint32_t count;
    uint32_t used; /* bytes of `area` the entries occupy */
    uint8_t area[SXFS3_XATTR_AREA];
};

struct sxfs3_journal_superblock {
    struct sxfs3_block_header header;
    uint64_t first_sequence;
    uint32_t first_block; /* position in the ring, 1 .. blocks-1 */
    uint32_t blocks;
    uint8_t reserved[SXFS3_BLOCK_SIZE - 48u];
};

struct sxfs3_journal_descriptor {
    struct sxfs3_block_header header;
    uint32_t count;
    uint32_t reserved;
    uint64_t tags[SXFS3_JOURNAL_DESC_TAGS];
};

struct sxfs3_journal_commit {
    struct sxfs3_block_header header;
    uint64_t sequence;
    uint64_t time;
    uint32_t checksum;
    uint8_t reserved[SXFS3_BLOCK_SIZE - 52u];
};

SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_superblock) == SXFS3_SUPERBLOCK_SIZE, "superblock: 512 bytes");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_superblock, label) == 152, "superblock: label at 152");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_superblock, inode_size) == 240, "superblock: inode_size at 240");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_superblock, backup_superblock) == 264, "superblock: backups at 264");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_group_desc) == SXFS3_GROUP_DESC_SIZE, "group descriptor: 64 bytes");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_group_desc, checksum) == 60, "group descriptor: checksum at 60");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_block_header) == 32, "block header: 32 bytes");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_inode) == SXFS3_INODE_SIZE, "inode: 256 bytes");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_inode, parent) == 96, "inode: parent at 96");
SXFS3_STATIC_ASSERT(offsetof(struct sxfs3_inode, data) == 128, "inode: data at 128");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_extent) == SXFS3_EXTENT_SIZE, "extent: 24 bytes");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_extent_index) == SXFS3_EXTENT_SIZE, "extent index: 24 bytes");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_tree_header) + SXFS3_ROOT_EXTENTS * SXFS3_EXTENT_SIZE ==
                        SXFS3_INLINE_CAPACITY, "the tree root fills the inode's data");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_extent_node) <= SXFS3_BLOCK_SIZE, "extent node fits a block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_chunk_table) == SXFS3_BLOCK_SIZE, "chunk table: one block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_dir_record) == 16 && offsetof(struct sxfs3_dir_record, type) == 11,
                    "directory record header: 12 bytes used");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_dir_index) == SXFS3_BLOCK_SIZE, "directory index: one block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_xattr_block) == SXFS3_BLOCK_SIZE, "xattr block: one block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_journal_superblock) == SXFS3_BLOCK_SIZE, "journal superblock: one block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_journal_descriptor) == SXFS3_BLOCK_SIZE, "journal descriptor: one block");
SXFS3_STATIC_ASSERT(sizeof(struct sxfs3_journal_commit) == SXFS3_BLOCK_SIZE, "journal commit: one block");

/* --- Checksums ------------------------------------------------------------- */
/* CRC32C (Castagnoli, reflected 0x82F63B78). crc(seed, bytes) continues a CRC:
 * crc(0, x) is the standard CRC32C and crc(crc(0, a), b) == crc(0, a ++ b).
 * Four bits at a time from a 16-entry table (entry i is i run through four
 * steps of the polynomial): 64 bytes in every translation unit instead of
 * the 1 KiB of a byte table, and a quarter of the bitwise loop's steps.
 * libsxfs3 keeps a faster copy for file data. */
static const uint32_t sxfs3_crc32c_nibbles[16] = {
    0x00000000u, 0x105EC76Fu, 0x20BD8EDEu, 0x30E349B1u, 0x417B1DBCu, 0x5125DAD3u, 0x61C69362u, 0x7198540Du,
    0x82F63B78u, 0x92A8FC17u, 0xA24BB5A6u, 0xB21572C9u, 0xC38D26C4u, 0xD3D3E1ABu, 0xE330A81Au, 0xF36E6F75u,
};

static inline uint32_t sxfs3_crc32c(uint32_t seed, const void* data, size_t count) {
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = ~seed;
    for (size_t index = 0; index < count; ++index) {
        crc ^= bytes[index];
        crc = (crc >> 4) ^ sxfs3_crc32c_nibbles[crc & 15u];
        crc = (crc >> 4) ^ sxfs3_crc32c_nibbles[crc & 15u];
    }
    return ~crc;
}

/* crc over `count` bytes with the 4 bytes at `field_offset` read as zero. */
static inline uint32_t sxfs3_crc32c_skip(uint32_t seed, const void* data, size_t count, size_t field_offset) {
    static const uint8_t zero[4] = {0, 0, 0, 0};
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = sxfs3_crc32c(seed, bytes, field_offset);
    crc = sxfs3_crc32c(crc, zero, 4);
    return sxfs3_crc32c(crc, bytes + field_offset + 4, count - field_offset - 4);
}

static inline uint32_t sxfs3_volume_seed(const struct sxfs3_superblock* sb) {
    return sxfs3_crc32c(0, sb->uuid, sizeof(sb->uuid));
}

static inline uint32_t sxfs3_superblock_checksum(const struct sxfs3_superblock* sb) {
    return sxfs3_crc32c_skip(0, sb, sizeof(*sb), offsetof(struct sxfs3_superblock, checksum));
}

static inline uint32_t sxfs3_group_desc_checksum(uint32_t volume_seed, uint32_t group,
                                                 const struct sxfs3_group_desc* desc) {
    const uint8_t index[4] = {(uint8_t)group, (uint8_t)(group >> 8), (uint8_t)(group >> 16),
                              (uint8_t)(group >> 24)};
    return sxfs3_crc32c_skip(sxfs3_crc32c(volume_seed, index, 4), desc, sizeof(*desc),
                             offsetof(struct sxfs3_group_desc, checksum));
}

static inline uint32_t sxfs3_bitmap_checksum(uint32_t volume_seed, const void* bitmap_block) {
    return sxfs3_crc32c(volume_seed, bitmap_block, SXFS3_BLOCK_SIZE);
}

static inline uint32_t sxfs3_block_checksum(uint32_t volume_seed, const void* block) {
    return sxfs3_crc32c_skip(volume_seed, block, SXFS3_BLOCK_SIZE, offsetof(struct sxfs3_block_header, checksum));
}

static inline uint32_t sxfs3_inode_checksum(uint32_t volume_seed, const struct sxfs3_inode* inode) {
    return sxfs3_crc32c_skip(volume_seed, inode, sizeof(*inode), offsetof(struct sxfs3_inode, checksum));
}

/* The directory hash, low bit cleared (an index entry uses it to say that its
 * range continues the previous one's last hash). */
static inline uint32_t sxfs3_name_hash(const struct sxfs3_superblock* sb, const void* name, size_t length) {
    return sxfs3_crc32c(sxfs3_crc32c(0, sb->hash_seed, sizeof(sb->hash_seed)), name, length) &
        ~(uint32_t)SXFS3_HASH_CONTINUES;
}

/* --- Superblock ------------------------------------------------------------ */

enum sxfs3_mount_class {
    SXFS3_MOUNT_WRITABLE = 0,  /* every feature known */
    SXFS3_MOUNT_READ_ONLY = 1, /* an unknown ro_compat feature */
    SXFS3_MOUNT_REFUSED = 2,   /* invalid, or an unknown incompat feature */
};

static inline int sxfs3_magic_equals(const char a[8], const char b[8]) {
    for (int i = 0; i < 8; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static inline uint64_t sxfs3_div_round_up(uint64_t value, uint64_t divisor) {
    return value / divisor + (value % divisor != 0 ? 1u : 0u);
}

static inline uint32_t sxfs3_group_count_for(uint64_t total_blocks) {
    return (uint32_t)sxfs3_div_round_up(total_blocks, SXFS3_BLOCKS_PER_GROUP);
}

static inline uint32_t sxfs3_gdt_blocks_for(uint32_t group_count) {
    return (uint32_t)sxfs3_div_round_up(group_count, SXFS3_GROUP_DESCS_PER_BLOCK);
}

/* Blocks in group `group` of a volume of `total_blocks` (the last may be short). */
static inline uint32_t sxfs3_group_blocks(uint64_t total_blocks, uint32_t group) {
    const uint64_t first = (uint64_t)group * SXFS3_BLOCKS_PER_GROUP;
    const uint64_t rest = total_blocks - first;
    return rest < SXFS3_BLOCKS_PER_GROUP ? (uint32_t)rest : SXFS3_BLOCKS_PER_GROUP;
}

/* Where the two backup superblocks must be: group 1's first block (0 when
 * there is one group) and the volume's last block. */
static inline uint64_t sxfs3_backup_location(uint64_t total_blocks, int which) {
    if (which == 0) {
        return total_blocks > SXFS3_BLOCKS_PER_GROUP ? SXFS3_BLOCKS_PER_GROUP : 0u;
    }
    return total_blocks - 1u;
}

/* Whether a superblock is valid by itself, and how it may be mounted. The
 * fixed fields must have the one value v3 knows; the geometry must be
 * consistent with total_blocks and fit inside the volume. Feature masks are
 * compared last, so an unknown feature on an otherwise valid superblock is
 * what decides between read-only and refused. */
static inline enum sxfs3_mount_class sxfs3_superblock_class(const struct sxfs3_superblock* sb) {
    if (!sxfs3_magic_equals(sb->magic, sxfs3_superblock_magic) || sb->version != SXFS3_VERSION ||
        sb->checksum != sxfs3_superblock_checksum(sb)) {
        return SXFS3_MOUNT_REFUSED;
    }
    if (sb->block_size != SXFS3_BLOCK_SIZE || sb->blocks_per_group != SXFS3_BLOCKS_PER_GROUP ||
        sb->inode_size != SXFS3_INODE_SIZE || sb->chunk_inodes != SXFS3_CHUNK_INODES ||
        sb->max_name != SXFS3_MAX_NAME || sb->error_policy > SXFS3_ERRORS_STOP ||
        (sb->flags & ~SXFS3_KNOWN_FLAGS) != 0) {
        return SXFS3_MOUNT_REFUSED;
    }
    if (sb->total_blocks < SXFS3_MIN_TOTAL_BLOCKS || sb->total_blocks > (1ull << 48) ||
        sb->group_count != sxfs3_group_count_for(sb->total_blocks) ||
        sb->gdt_blocks != sxfs3_gdt_blocks_for(sb->group_count) || sb->gdt_block != 1u) {
        return SXFS3_MOUNT_REFUSED;
    }
    const uint64_t journal_end = sb->journal_block + sb->journal_blocks;
    if (sb->journal_blocks < SXFS3_MIN_JOURNAL_BLOCKS || sb->journal_block < sb->gdt_block + sb->gdt_blocks ||
        journal_end > SXFS3_BLOCKS_PER_GROUP || journal_end > sb->total_blocks) {
        return SXFS3_MOUNT_REFUSED;
    }
    if (sb->root_ino == 0 || sb->backup_superblock[0] != sxfs3_backup_location(sb->total_blocks, 0) ||
        sb->backup_superblock[1] != sxfs3_backup_location(sb->total_blocks, 1)) {
        return SXFS3_MOUNT_REFUSED;
    }
    if ((sb->incompat & ~SXFS3_KNOWN_INCOMPAT) != 0) {
        return SXFS3_MOUNT_REFUSED;
    }
    if ((sb->ro_compat & ~SXFS3_KNOWN_RO_COMPAT) != 0) {
        return SXFS3_MOUNT_READ_ONLY;
    }
    return SXFS3_MOUNT_WRITABLE;
}

/* --- Group descriptors ----------------------------------------------------- */

/* A descriptor is well formed by itself: its checksum, zero reserved fields,
 * its bitmap and chunk table inside its own group. Whether the counts match
 * the bitmap needs the bitmap and is the walker's. */
static inline int sxfs3_group_desc_valid(const struct sxfs3_superblock* sb, uint32_t group,
                                         const struct sxfs3_group_desc* desc) {
    const uint64_t first = (uint64_t)group * SXFS3_BLOCKS_PER_GROUP;
    const uint64_t end = first + sxfs3_group_blocks(sb->total_blocks, group);
    if (desc->checksum != sxfs3_group_desc_checksum(sxfs3_volume_seed(sb), group, desc) || desc->flags != 0) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(desc->reserved); ++i) {
        if (desc->reserved[i] != 0) {
            return 0;
        }
    }
    if (desc->block_bitmap < first || desc->block_bitmap >= end) {
        return 0;
    }
    if (desc->chunk_table != 0 && (desc->chunk_table < first || desc->chunk_table >= end)) {
        return 0;
    }
    return desc->free_blocks <= end - first && desc->largest_free_run <= desc->free_blocks &&
        desc->free_inodes <= (uint64_t)desc->chunk_count * SXFS3_CHUNK_INODES;
}

/* --- Inode numbers --------------------------------------------------------- */

static inline uint64_t sxfs3_ino_of(uint64_t chunk_first_block, uint32_t slot) {
    return (chunk_first_block / SXFS3_CHUNK_BLOCKS) * SXFS3_CHUNK_INODES + slot;
}

static inline uint64_t sxfs3_ino_chunk(uint64_t ino) {
    return (ino / SXFS3_CHUNK_INODES) * SXFS3_CHUNK_BLOCKS;
}

static inline uint32_t sxfs3_ino_slot(uint64_t ino) {
    return (uint32_t)(ino % SXFS3_CHUNK_INODES);
}

/* The block holding `ino`, and the record's byte offset inside it. */
static inline uint64_t sxfs3_ino_block(uint64_t ino) {
    return sxfs3_ino_chunk(ino) + sxfs3_ino_slot(ino) / SXFS3_INODES_PER_BLOCK;
}

static inline uint32_t sxfs3_ino_offset(uint64_t ino) {
    return (sxfs3_ino_slot(ino) % SXFS3_INODES_PER_BLOCK) * SXFS3_INODE_SIZE;
}

/* --- Metadata blocks ------------------------------------------------------- */

/* Whether a block read from `location` is a valid block of kind `kind`
 * belonging to `owner`: kind, checksum, its own number and owner. */
static inline int sxfs3_block_valid(uint32_t volume_seed, const void* block, uint32_t kind, uint64_t location,
                                    uint64_t owner) {
    const struct sxfs3_block_header* header = (const struct sxfs3_block_header*)block;
    return header->magic == kind && header->block == location && header->owner == owner &&
        header->checksum == sxfs3_block_checksum(volume_seed, block);
}

/* --- Inodes ---------------------------------------------------------------- */

static inline int sxfs3_inode_is_free(const struct sxfs3_inode* inode) {
    const uint8_t* bytes = (const uint8_t*)inode;
    for (size_t i = 0; i < sizeof(*inode); ++i) {
        if (i >= offsetof(struct sxfs3_inode, generation) && i < offsetof(struct sxfs3_inode, generation) + 4) {
            continue;
        }
        if (bytes[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static inline uint32_t sxfs3_mode_type(uint16_t mode) {
    return (uint32_t)mode & SXFS3_MODE_TYPE_MASK;
}

static inline uint8_t sxfs3_dirent_type_of(uint16_t mode) {
    switch (sxfs3_mode_type(mode)) {
    case SXFS3_MODE_FILE:
        return SXFS3_DT_FILE;
    case SXFS3_MODE_DIRECTORY:
        return SXFS3_DT_DIRECTORY;
    case SXFS3_MODE_SYMLINK:
        return SXFS3_DT_SYMLINK;
    default:
        return 0;
    }
}

/* Whether an allocated inode record at number `ino` is well formed by itself:
 * checksum, its own number, a known type and flags, timestamps' nanoseconds
 * below one second, the flags its type allows, and an inline size that fits.
 * The extent tree and the counts are checked by whoever walks them. */
static inline int sxfs3_inode_valid(uint32_t volume_seed, uint64_t ino, const struct sxfs3_inode* inode) {
    if (inode->checksum != sxfs3_inode_checksum(volume_seed, inode) || inode->ino != ino) {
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
    const int indexed = (inode->flags & SXFS3_INODE_INDEXED) != 0;
    if (type == SXFS3_MODE_DIRECTORY) {
        return !inline_data && inode->size % SXFS3_BLOCK_SIZE == 0 &&
            (inode->link_count == 1 || inode->link_count == 0);
    }
    if (indexed) {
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

/* --- Extent trees ---------------------------------------------------------- */

/* A tree header holding `capacity` entries is valid by itself. */
static inline int sxfs3_tree_header_valid(const struct sxfs3_tree_header* tree, uint16_t capacity) {
    return tree->magic == SXFS3_TREE_MAGIC && tree->capacity == capacity && tree->count <= capacity &&
        tree->depth <= SXFS3_TREE_MAX_DEPTH;
}

/* Whether a leaf extent is well formed inside a volume of `total_blocks`. */
static inline int sxfs3_extent_valid(const struct sxfs3_extent* extent, uint64_t total_blocks) {
    return extent->length != 0 && (extent->flags & ~SXFS3_KNOWN_EXTENT_FLAGS) == 0 && extent->physical != 0 &&
        extent->physical < total_blocks && extent->length <= total_blocks - extent->physical &&
        extent->logical <= (UINT64_MAX / SXFS3_BLOCK_SIZE) - extent->length;
}

/* --- Directories ----------------------------------------------------------- */

static inline uint32_t sxfs3_dir_record_size(uint32_t name_length) {
    return (SXFS3_DIR_RECORD_HEADER + name_length + 7u) & ~7u;
}

/* A name is 1..255 bytes, without '/' or NUL, and not "." or "..". */
static inline int sxfs3_name_valid(const char* name, uint32_t length) {
    if (length == 0 || length > SXFS3_MAX_NAME) {
        return 0;
    }
    if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    for (uint32_t i = 0; i < length; ++i) {
        if (name[i] == '/' || name[i] == '\0') {
            return 0;
        }
    }
    return 1;
}

/* Checks the record at `offset` of a leaf block: it lies inside the block,
 * its length is a multiple of 8 and holds its name, the padding is zero, and
 * a used record carries a valid name and type. Returns its length, or 0 if
 * it is malformed. The records of a valid block cover it exactly, starting at
 * 32. */
static inline uint32_t sxfs3_dir_record_check(const uint8_t* block, uint32_t offset) {
    if (offset < sizeof(struct sxfs3_block_header) || offset + SXFS3_DIR_RECORD_HEADER > SXFS3_BLOCK_SIZE ||
        offset % 8u != 0) {
        return 0;
    }
    const struct sxfs3_dir_record* record = (const struct sxfs3_dir_record*)(block + offset);
    const uint32_t length = record->record_length;
    if (length < SXFS3_DIR_RECORD_HEADER || length % 8u != 0 || length > SXFS3_BLOCK_SIZE - offset) {
        return 0;
    }
    if (record->ino == 0) {
        return length;
    }
    if (length < sxfs3_dir_record_size(record->name_length) ||
        !sxfs3_name_valid((const char*)block + offset + SXFS3_DIR_RECORD_HEADER, record->name_length) ||
        record->type < SXFS3_DT_FILE || record->type > SXFS3_DT_SYMLINK) {
        return 0;
    }
    for (uint32_t i = SXFS3_DIR_RECORD_HEADER + record->name_length; i < length; ++i) {
        if (block[offset + i] != 0) {
            return 0;
        }
    }
    return length;
}

/* An index block's own fields: capacity, count, depth, ascending hashes with
 * entry 0 at 0. */
static inline int sxfs3_dir_index_valid(const struct sxfs3_dir_index* index) {
    if (index->capacity != SXFS3_DIR_INDEX_ENTRIES || index->count == 0 || index->count > index->capacity ||
        index->depth > SXFS3_DIR_INDEX_MAX_DEPTH || index->reserved[0] != 0 || index->reserved[1] != 0 ||
        index->reserved[2] != 0 || index->entries[0].hash != 0) {
        return 0;
    }
    for (uint32_t i = 1; i < index->count; ++i) {
        const uint32_t previous = index->entries[i - 1].hash & ~(uint32_t)SXFS3_HASH_CONTINUES;
        const uint32_t current = index->entries[i].hash & ~(uint32_t)SXFS3_HASH_CONTINUES;
        const int continues = (index->entries[i].hash & SXFS3_HASH_CONTINUES) != 0;
        if (current < previous || (current == previous && !continues)) {
            return 0;
        }
    }
    return 1;
}

/* Whether `hash` belongs to index entry `i`: from its hash up to the next
 * entry's, or equal to the next entry's when that one continues. */
static inline int sxfs3_dir_index_covers(const struct sxfs3_dir_index* index, uint32_t i, uint32_t hash) {
    const uint32_t low = index->entries[i].hash & ~(uint32_t)SXFS3_HASH_CONTINUES;
    if (hash < low) {
        return 0;
    }
    if (i + 1u >= index->count) {
        return 1;
    }
    const uint32_t high = index->entries[i + 1u].hash & ~(uint32_t)SXFS3_HASH_CONTINUES;
    const int next_continues = (index->entries[i + 1u].hash & SXFS3_HASH_CONTINUES) != 0;
    return hash < high || (hash == high && next_continues);
}

#endif /* SXFS_SXFS3_FORMAT_H */
