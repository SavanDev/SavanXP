#pragma once

/* What the volume holding an open file keeps (SXN_SYS_QUERY_VOLUME).
 * SAVANXP_VOLUME_RECORDS_OWNERS: the file's owner and permission bits are
 * its own. Without it (FAT) stat reports bits made up from the volume's
 * owner, chmod is refused, and a copy that keeps the source's mode keeps
 * nothing real. */
#define SAVANXP_VOLUME_RECORDS_OWNERS 1ul

/* The flags of the volume holding `fd`, or a negative errno. */
long savanxp_volume_flags(int fd);
