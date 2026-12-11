#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/fs.hpp"

struct sxfs3_check_report;

/* SxFS v3 (docs/fs/SXFS_V3_FORMAT.md) as an fs::Driver: libsxfs3
 * (libsxfs3/sxfs3.c), the same library the host tools and tests run,
 * compiled freestanding into the kernel over block::. See
 * docs/fs/SXFS3_DRIVER.md. */
namespace sxfs3 {

const fs::Driver& driver();

// sxfs3_check on a mounted volume, between operations: the consistency
// report SAVANXP_SYS_FSCHECK gives for a v3 root. False if `volume` is not
// one of this driver's or the check could not run.
bool check(fs::VolumeId volume, sxfs3_check_report& out);

// Sector 0 of an SxFS v3 volume: the superblock magic v2 shares, then
// version 3. What probe checks first and what storage:: reports as "sxfs3".
inline bool is_superblock(const uint8_t* sector) {
    static const char magic[8] = {'S', 'X', 'F', 'S', 0, 0, 0, 0};
    for (int i = 0; i < 8; ++i) {
        if (static_cast<char>(sector[i]) != magic[i]) {
            return false;
        }
    }
    const uint32_t version = static_cast<uint32_t>(sector[8]) | (static_cast<uint32_t>(sector[9]) << 8) |
        (static_cast<uint32_t>(sector[10]) << 16) | (static_cast<uint32_t>(sector[11]) << 24);
    return version == 3;
}

} // namespace sxfs3
