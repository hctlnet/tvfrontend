/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The spectrum of a satellite network (full screen, over the server page; our
 * tvheadend fork with the Neumo driver): the result of the last blind scan
 * with its carriers and the transponders of the network, a new blind scan,
 * tuning a carrier, and the live view of a narrow window for turning a dish or
 * an LNB by hand, with the C/N of a second tuner. Main thread only.
 */
#pragma once

void spectrum_init(void);
/* ways: "fixed", "rotor", "fixed rotor" or ""; khz, pol: the carrier to select (0: none) */
void spectrum_open(const char *net_uuid, const char *name, const char *ways, unsigned khz, char pol);
/* the live view for turning the dish: the arrows move it in steps. own: the network is that of the satellite, else only
 * its way to the LNB is used and nothing of it is shown. Closed with Back */
void spectrum_turn(const char *net_uuid, const char *name, int own);
void spectrum_scan(void); /* asks which blind scan to start */
void spectrum_dish_changed(void);
void spectrum_close(void);
void spectrum_pause(int on); /* TVF is in the background: nothing is asked for, and the live view lets go of its tuners */
int spectrum_visible(void);
int spectrum_live(void); /* the live view runs */
int spectrum_waits(void); /* a blind scan or the live view has no signal yet: the dish may turn for it */
int spectrum_key(int key);
int spectrum_pointer(int ev, int x, int y);
void spectrum_wheel(int dir);
void spectrum_note(const char *text); /* until the next key */
const char *spectrum_color_hint(int key); /* as server_color_hint() */
