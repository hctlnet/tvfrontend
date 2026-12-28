/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Repairs DASH manifests that do not say at what time their media begin.
 *
 * A segment carries its own decode time. If the first one of a period does not
 * begin at 0, the manifest has to name the difference (presentationTimeOffset).
 * Some recordings of live channels leave it out, although their segments go on
 * with the clock of the live stream. LG's player then waits for a time that is
 * years away: it loads one segment of each kind and shows nothing.
 */
#pragma once

#include <stddef.h>

/* Reads up to n bytes from the beginning of url into buf, returns how many */
typedef size_t (*mpdtime_head_fn)(const char *url, unsigned char *buf, size_t n);

/* The manifest that came from url, with the missing times. They are read from
 * the first segments. NULL = nothing is missing, or it cannot be told: use the
 * manifest as it is. The caller frees the result. */
char *mpdtime_fix(const char *mpd, size_t len, const char *url, mpdtime_head_fn head, size_t *outlen);
