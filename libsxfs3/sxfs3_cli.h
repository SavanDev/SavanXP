/*
 * sxfs3_cli.h -- sxfs-cli's v3 commands (sxfs3_cli.c).
 */
#ifndef SXFS3_CLI_H
#define SXFS3_CLI_H

/* Whether the file at `path` starts with an SxFS v3 superblock: the magic
 * v2 shares, then version 3. */
int sxfs3_cli_is_v3(const char* path);

/* Runs a v3 command with sxfs-cli's argv. Returns the exit code; 2 means
 * the arguments did not match a v3 command. */
int sxfs3_cli_main(int argc, char** argv);

#include <stdint.h>

/* The v3 side of `sxfs-cli migrate` (libsxfs/sxfs_cli.c): a candidate image
 * filled entry by entry, then reopened read-only to compare each entry with
 * the source. Each returns an SXFS3_* code. */
struct sxfs3_sink;
int sxfs3_sink_create(const char* path, uint32_t sectors, struct sxfs3_sink** out);
int sxfs3_sink_root(struct sxfs3_sink* sink, uint32_t uid, uint32_t gid, uint16_t permissions, uint64_t mtime);
int sxfs3_sink_directory(struct sxfs3_sink* sink, const char* relative, uint32_t uid, uint32_t gid,
                         uint16_t permissions, uint64_t mtime);
int sxfs3_sink_file(struct sxfs3_sink* sink, const char* relative, const void* data, uint64_t size, uint32_t uid,
                    uint32_t gid, uint16_t permissions, uint64_t mtime);
int sxfs3_sink_close(struct sxfs3_sink* sink);
int sxfs3_sink_open_check(const char* path, struct sxfs3_sink** out);
int sxfs3_sink_compare(struct sxfs3_sink* sink, const char* relative, int directory, const void* data,
                       uint64_t size, uint32_t uid, uint32_t gid, uint16_t permissions, uint64_t mtime);
uint64_t sxfs3_sink_inodes(struct sxfs3_sink* sink);
int sxfs3_sink_close_check(struct sxfs3_sink* sink);
/* `sxfs-cli check` on a v3 image: 0 when valid. */
int sxfs3_cli_check(const char* path);

#endif /* SXFS3_CLI_H */
