/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Programme source: channels, groups, events and recording entries directly
 * via HTSP from tvh (htsp.c), the channel state (current, previous) in the app.
 * Answers the UI's live/EPG requests (tvsrc_tune, _step,
 * _grid, _schedule ...) via tvsrc_actions. Recordings, timers and
 * resume positions are handled by tvrec.c (also HTSP). Live is always an
 * HTSP subscription (htsp://), also for IPTV channels; tvsrc builds the logos itself.
 * Main thread only.
 */
#pragma once

#include <stdint.h>

#include "cJSON.h"
#include "osd.h"
#include "tvrec.h"

typedef struct {
    char tvh_host[64];
    int htsp_port;           /* 9982 */
    int http_port;           /* 9981 (live stream) */
    char user[64], pass[64]; /* tvh user (HTSP, HTTP) */
    char radio_profile[64];  /* tvh stream profile for radio channels ("": tvh's default) */
    int dvr_read_only;       /* test: do not write timers/positions to tvh */
} tvsrc_cfg;

/* channel for the app: only valid during the call of act.play */
typedef struct {
    int channel;
    const char *name, *url, *icon; /* url: htsp://host:port/<channel> or IPTV directly */
    int initial;                   /* start or tvh reconnected */
    const char *variant;           /* regional variant chosen, "" = the default or none */
    epg_entry now, next;
} tvsrc_play_info;

/* to the app (main thread); ownership of cJSON values passes to the receiver */
typedef struct {
    void (*play)(const tvsrc_play_info *p);
    void (*now_next)(const epg_entry *now, const epg_entry *next); /* current channel */
    void (*groups_changed)(void); /* groups or recording markers: reload the open EPG */
    /* EPG grid (reply to tvsrc_grid): groupid "groups", groups [{id,
     * label, start}], start, duration, currentChannel, channels [{id, name,
     * icon, broadcasts}] */
    void (*grid)(cJSON *grid);
    /* a channel's schedule from now (tvsrc_schedule, also after timer
     * changes): channel, name, icon, broadcasts (up to 12, 24 h) */
    void (*schedule)(cJSON *schedule);
    /* what a search found (tvsrc_search, also after timer changes): text, total,
     * events: as the broadcasts, with channel, name, icon; error, if tvh
     * refused */
    void (*found)(cJSON *found);
    void (*connected)(int up); /* connection to tvh (ready or gone) */
    void (*noaccess)(void);    /* tvh refuses the user (login wrong or missing) */
} tvsrc_actions;

/* channel/last: remembered channel state (0 = none); ra: for tvrec */
void tvsrc_start(const tvsrc_cfg *c, const tvsrc_actions *a, const tvrec_actions *ra, int channel, int last);

/* play channel num, channel +1/-1 (dir), the previous one, the current one again */
void tvsrc_tune(int num);
void tvsrc_step(int dir);
void tvsrc_tune_last(void);
void tvsrc_tune_current(void);
/* refresh now/next of the current channel (act.now_next) */
void tvsrc_refresh_now_next(void);
/* EPG grid from start (0 = now) for duration s (0 = 3 h) -> act.grid */
void tvsrc_grid(int64_t start, int64_t duration);
/* schedule of channel num -> act.schedule; region: that of this regional
 * variant (NULL = of the one chosen) */
void tvsrc_schedule(int num, const char *region);

/* search the whole guide of tvh for a text, in the titles or (all) also in the
 * subtitles, descriptions and names -> act.found; the first 200 events. It is
 * the schedule of the channels, not that of their other regional variants.
 * NULL or "" ends it. */
void tvsrc_search(const char *text, int all);

/* process messages from tvh, clean up (main loop) */
void tvsrc_poll(void);

/* channel state (for remembering) */
int tvsrc_channel(void);
/* HTSP channel ID for the reception info (tvhstat) of channel num: only
 * DVB channels (not IPTV, which may bypass tvh), otherwise 0 */
uint32_t tvsrc_status_channel(int num);

/* Event for the info window (current or next one of channel num). The
 * texts belong to tvsrc and are valid until the next tvsrc_poll. 1 = found */
typedef struct {
    uint32_t id;
    int64_t start, stop;
    const char *title, *subtitle, *summary, *text; /* text = long description */
    const char *onscreen;  /* episode according to the provider ("S02E05"), "" = none */
    char image[512];       /* ready-made URL, "" = no image */
    unsigned genre;        /* DVB contentType (0x10 movie ...), 0 = none */
    unsigned year, age, season, episode;
    int regional;          /* the regional variants of the channel differ here */
} tvsrc_event;
int tvsrc_event_info(int num, int next, tvsrc_event *out);
int tvsrc_last(void);

/* Regional variants of a channel (our tvheadend fork: ORF 2 for each state as one
 * channel), chosen like an audio track and remembered per channel. The
 * schedule of the channel (now/next, grid, info) is that of the variant
 * chosen. Names (owned by tvsrc, valid until the next tvsrc_poll), 0 = the
 * channel has none; *def = the default variant of tvh, *chosen = index of the
 * one chosen here, -1 = the default */
int tvsrc_variants(int num, const char **names, int max, const char **def, int *chosen);
/* choose one (NULL = the default of tvh) and play it if the channel is on */
void tvsrc_set_variant(int num, const char *name);
/* the regions of channel num from start for duration s, one below the other for
 * the EPG: [{id, region, chosen, broadcasts}], owned by the caller; NULL = none */
cJSON *tvsrc_regions(int num, int64_t start, int64_t duration);
/* what the other variants show at the time of this event, a line each
 * ("Wien: 19:00 Wien heute"); returns the number of lines */
int tvsrc_other_regions(uint32_t event, char *out, size_t n);

/* For Kodi/Kore (kodi.c), main thread. Groups (tvh tags) in tvh order:
 * ID and name (owned by tvsrc, valid until the next tvsrc_poll) */
int tvsrc_groups(uint32_t *ids, const char **names, int max);
int tvsrc_group_name(uint32_t tag, char *out, size_t n);
/* channel numbers of the group (tag 0 = all), by number, only radio channels
 * (radio 1) or only the others (0); returns the count (also beyond max) */
int tvsrc_channels_kind(uint32_t tag, int radio, int *nums, int max);
/* the channel is a radio channel (all its services are radio services) */
int tvsrc_channel_radio(int num);
/* the radio channel (the lowest number) one of whose services has this
 * service id (DAB: the SId, RDS: the PI; tvh fork), 0 = none */
int tvsrc_channel_by_sid(unsigned sid);
/* play channel num without making the one before it the previous channel
 * (a switch for a traffic announcement and back) */
void tvsrc_tune_keep_last(int num);
int tvsrc_channel_meta(int num, char *name, size_t nn, char *icon, size_t ni);
/* known events of the channel, by start time */
int tvsrc_events(int num, tvsrc_event *out, int max);
/* event by HTSP ID, *num = channel */
int tvsrc_event_by_id(uint32_t id, tvsrc_event *out, int *num);
