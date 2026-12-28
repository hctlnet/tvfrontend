/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Keeps a tuner of tvheadend on a transponder, as the satellite finder needs
 * it: the raw stream of the transponder (/stream/mux/<uuid>) is opened with
 * PID 0 alone, a few packets a second, and thrown away. How well it is
 * received is then told by status/inputs. Goes with any tvheadend; the user
 * needs the right for advanced streaming. Main thread only (the connection has
 * a thread of its own).
 */
#pragma once

typedef enum {
    MUXHOLD_NONE,    /* nothing is held */
    MUXHOLD_WAITING, /* asked for, no packet yet (tuning, a dish that turns, no signal) */
    MUXHOLD_RUNNING, /* packets come */
    MUXHOLD_ENDED    /* refused or broken off, see muxhold_status */
} muxhold_state;

/* another one ends first */
void muxhold_start(const char *mux_uuid);
void muxhold_stop(void);
muxhold_state muxhold_get(void);
/* the HTTP status of the answer, 0 = none (503: no tuner is free or able) */
int muxhold_status(void);
