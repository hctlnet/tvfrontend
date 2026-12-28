/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Teletext and subtitles from the HTSP subscription: a dedicated store with all
 * teletext pages (ttxdec) and the DVB subtitles (dvbsubdec), filled with
 * whatever tvh is currently delivering - live or from the timeshift. The pages
 * survive jumps and reconnects of the same channel, the subtitle events
 * do not (new time base).
 *
 * Queried via fetch_get with "local:ttx/..." (ttx.c, subs.c, hbbweb.c;
 * JSON as formerly with the dvb-buffer server):
 *   local:ttx/pages, local:ttx/<page>[?sub=<hex>], local:ttx/subtitles[?page=&since=],
 *   local:ttx/dvbsub[?pid=<index>&page=<composition>&since=], local:ttx/hbbtv (AIT)
 * The timestamps are those of the HTSP stream - the same as player_stream_pts.
 */
#pragma once

#include "player.h"

/* hooks into the player (feeder thread) and into fetch ("local:") */
void sidedata_init(player *p);

/* channel change (main thread): discard everything, the next subscription rebuilds */
void sidedata_reset(void);

/* HbbTV stream events (tvh fork: DSMCC streams with the DSM-CC stream
 * descriptor sections, ETSI TS 102 809): every new version of a stream event
 * once, oldest first (main thread). 1 = ev filled, 0 = none */
typedef struct {
    int component_tag;       /* of its stream, -1 = unknown */
    int event_id;
    unsigned long long npt;  /* 0 = "do it now" */
    int len;                 /* private data */
    unsigned char data[256];
} sidedata_stream_event;
int sidedata_stream_event_next(sidedata_stream_event *ev);

/* current subscription has teletext */
int sidedata_has_teletext(void);

/* the AIT of the subscription: another number for each complete one, also when the service
 * has none; 0 = not known (nothing subscribed, or its sections are still coming).
 * local:ttx/hbbtv: {"apps": [{org, app, control, priority, name, url, carousel, bound (to the
 * service), teletext, timeshift (may run in it), unsupported}]} */
int sidedata_ait_serial(void);

/* the RadioText of the channel (RDS; DAB: its dynamic label) into out, UTF-8;
 * 1 = there is one */
#define RADIOTEXT_MAX 400 /* a dynamic label of DAB: 128 characters in UTF-8 */
int sidedata_radiotext(char *out, size_t n);

/* the item that is on (a song), by the RT+ of the channel's RDS: "artist –
 * title", or the title or the artist alone, into out (UTF-8); *covered = 1
 * when the RadioText that sidedata_radiotext gives says nothing else (it
 * need not be shown then). 1 = there is one */
int sidedata_playing(char *out, size_t n, int *covered);

/* traffic announcements in the RDS of the channel: TP (bit 1, the station
 * has them) and TA (bit 0, one is on now); 0 = none said */
int sidedata_traffic(void);

/* the programme type of the channel by its RDS (PTY 1-31, -1 = none told) and
 * the name it gives it (PTYN, "" = none) into ptyn */
int sidedata_pty(char *ptyn, size_t n);

/* the channel delivers nothing any more: what it said about traffic
 * announcements (its own, those of others) is void until it says it again.
 * Not by time: some stations send no RDS for half a minute */
void sidedata_traffic_lost(void);

/* a traffic announcement for the channel at another station (RDS EON): the
 * PI of that one (DAB: its SId), 0 = none */
unsigned sidedata_other_traffic(void);

/* The slide of the slideshow of the channel that is on (DAB, see rds.h): its
 * serial number, 0 = none. When that is not `have`, the image file in *data
 * (malloc, the caller frees it) and *len; else NULL. */
unsigned sidedata_slide(unsigned have, uint8_t **data, size_t *len);

/* teletext start page according to the PMT (hex, e.g. 0x100; tvh with
 * HTSP extension), 0 = unknown */
int sidedata_ttx_initial_page(void);
/* the initial page when HTSP did not name it (from the PMT); 0 = nothing to set */
void sidedata_set_ttx_initial(int page);
