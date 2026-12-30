/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The reception of the current channel (tvhstat.h) for those who look at it: in the banner below the logo, in the information
 * window and in the hint that a channel cannot be decrypted. Main thread only.
 */
#pragma once

#include "player.h"
#include "tvhstat.h"

#include <stddef.h>
#include <stdint.h>

/* Every pass of the main loop. want: the channel whose reception is to be watched (tvsrc_status_channel), 0 = none at the
 * moment; channel, variant: the one tuned and the region chosen for it ("" = none) */
void reception_tick(uint32_t want, int channel, const char *variant, player *pl);

/* into the information window, which has just been opened */
void reception_info(int channel, player *pl);

/* the second line of the "decryption failed" hint: CA systems and reception */
void reception_no_access(int channel, const tvhstat_info *i, char *out, size_t n);
