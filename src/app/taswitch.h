/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic announcements of other radio stations: asks the RDS of the station (sidedata.h) for them and tunes the one that
 * carries the announcement, and back again. When to do that is up to ta.h. Main thread only.
 */
#pragma once

typedef struct {
    int channel; /* the one tuned */
    int on;      /* it plays in the foreground */
    int paused;
    int hbbtv; /* the user is in the HbbTV app of the station */
} taswitch_live;

/* every pass of the main loop, while TVF is to switch over */
void taswitch_tick(const taswitch_live *l);
/* the channel tuned for an announcement, 0 = none */
int taswitch_to(void);
