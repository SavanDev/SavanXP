#pragma once

#include <stdint.h>
#include <stddef.h>

/* Raw status conventions. Paths for conditional removal must be absolute. */
long savanxp_write_if_unchanged(int fd, const void* data, size_t size, uint64_t* revision);
long savanxp_file_revision(int fd);
long savanxp_delete_if_unchanged(const char* path, const char* witness, const uint64_t revisions[2]);
