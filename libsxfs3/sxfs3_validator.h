/*
 * sxfs3_validator.h -- the C validator of SxFS v3 volumes.
 *
 * Applies the rules of "What a reader checks" in docs/fs/SXFS_V3_FORMAT.md to
 * a whole image held in memory, built on include/sxfs/sxfs3_format.h. The
 * fixtures (sxfs3_fixture_test.c) pin it against the specification, and
 * tests/host/sxfs3_reader.py, written from the page alone, must agree with it
 * on every image. The writer's tests (sxfs3_writer_test.c) use it to judge
 * what libsxfs3 writes, and sxfs-cli check runs it on v3 images.
 *
 * The report is a list of lines: "verdict ok|readonly|refused|corrupt", then,
 * for a mountable volume, the counts (inodes, orphans, unreachable, leaked,
 * replayed) and "tree" followed by one sorted line per reachable name.
 */
#ifndef SXFS3_VALIDATOR_H
#define SXFS3_VALIDATOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct sxfs3_text {
    char** lines;
    size_t count;
    size_t capacity;
};

/* Validates the `blocks` blocks at `data` (not modified: the journal is
 * replayed into a copy) and appends the report to `out`. `why`, when not
 * NULL, receives the first rule that failed, or NULL. */
void sxfs3_validate(const uint8_t* data, uint64_t blocks, struct sxfs3_text* out, const char** why);

/* The same, replaying the journal into `data` itself: for a private mapping
 * of an image too large to copy. */
void sxfs3_validate_in_place(uint8_t* data, uint64_t blocks, struct sxfs3_text* out, const char** why);

void sxfs3_text_add(struct sxfs3_text* text, const char* line);
void sxfs3_text_free(struct sxfs3_text* text);

#ifdef __cplusplus
}
#endif

#endif /* SXFS3_VALIDATOR_H */
