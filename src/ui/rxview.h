/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Reception of the current channel below the logo (tvh: provider, bars for SNR and
 * signal in the colour of the quality, the decryption as a framed box with ECM time
 * and reader below). The banner shows it compactly; the info window in detail with a
 * quality line (status, BER, UNC) and the DVB ids of the channel. Main thread only.
 */
#pragma once

#include "skin.h"

/* reception, preformatted (reception.c) */
typedef struct {
    char provider[64];
    int level;            /* quality: 0 unknown, 1 good, 2 weak, 3 bad/none */
    char snr[24];         /* "16,8 dB", "" = none */
    char signal[24];      /* "−65 dBm", "" = none */
    float snr_frac, signal_frac; /* 0..1 for bars */
    char errs[24];        /* "UNC 12", "" = none */
    char ca[40];          /* "Nagra 1830", "" = no decryption reported */
    char ca_time[16];     /* "305 ms" */
    char ca_via[40];      /* reader or "via newcamd" */
    int ca_failed;
    char error[64];       /* message from tvh */
    char quality[64];     /* detail: "Good · BER 0 · UNC 0", "" = none */
} osd_rx;

/* the values of the block for a skin view: rx.provider, rx.snr, rx.signal, rx.snr_v, rx.signal_v (0..1000),
 * rx.level, rx.ca, rx.ca_failed, rx.via, rx.quality, rx.ids. r NULL = no reception; detail: the error counters are
 * in the quality line, not in rx.via; ids "" or NULL = none */
void rxview_set(skin_view *v, const osd_rx *r, const char *ids, int detail);
