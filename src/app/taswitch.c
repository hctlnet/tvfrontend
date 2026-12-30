/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "taswitch.h"

#include "i18n.h"
#include "log.h"
#include "osd.h"
#include "recplay.h"
#include "sidedata.h"
#include "ta.h"
#include "tshift.h"
#include "tvsrc.h"

#include <SDL.h>
#include <stdio.h>

static ta_state ta;

int taswitch_to(void) { return ta.to; }

void taswitch_tick(const taswitch_live *l) {
    ta_input in = {.now = SDL_GetTicks(), .channel = l->channel, .live = l->on, .paused = l->paused, .hbbtv = l->hbbtv};
    in.recording = recplay_active();
    in.radio = tvsrc_channel_radio(l->channel);
    in.shifted = tshift_active();
    in.ta = sidedata_traffic() & 1;
    in.other_pi = sidedata_other_traffic();
    in.other_channel = in.other_pi ? tvsrc_channel_by_sid(in.other_pi) : 0;
    switch (ta_tick(&ta, &in)) {
    case TA_GO: {
        char name[128] = "", msg[256];
        tvsrc_channel_meta(ta.to, name, sizeof(name), NULL, 0);
        mt_log("[app] traffic announcement at PI %04X: switching from %d to %d %s", ta.pi, ta.from, ta.to, name);
        snprintf(msg, sizeof(msg), _("Traffic announcement on %s"), name);
        osd_message(msg, 4000, 0);
        tvsrc_tune_keep_last(ta.to);
        break;
    }
    case TA_BACK:
        mt_log("[app] traffic announcement on %d %s: back to %d", l->channel, ta.seen ? "over" : "not seen", ta.from);
        tvsrc_tune_keep_last(ta.from);
        break;
    case TA_LEFT:
        mt_log("[app] traffic announcement: channel %d tuned meanwhile, not going back", l->channel);
        break;
    case TA_NONE: break;
    }
}
