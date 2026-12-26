#pragma once

#include "abi/savanxp_native_abi.h"

/* Maps a device's (state, reason, flags) tuple to the two status sentences
 * shown in Device Manager's Properties dialog. Pure so host tests verify
 * every reachable (state x reason) combination. */
void devmgmt_status_sentences(const struct sxn_device_info *device, const char **first, const char **second);
