/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "reception.h"

#include "i18n.h"
#include "info.h"
#include "osd.h"
#include "tvsrc.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

static void num_de(char *out, size_t n, double v) {
    /* one decimal place, the language's decimal separator, a real minus sign */
    char t[32];
    snprintf(t, sizeof(t), "%.1f", v < 0 ? -v : v);
    char *d = strchr(t, '.');
    if (d) *d = i18n_decimal();
    snprintf(out, n, "%s%s", v < 0 ? "\xE2\x88\x92" : "", t);
}

static float frac(double v, double lo, double hi) {
    double f = (v - lo) / (hi - lo);
    return (float) (f < 0 ? 0 : f > 1 ? 1 : f);
}

/* the reception of the current channel, preformatted (banner, info window); 0 = none */
static int rx_build(int channel, const tvhstat_info *i, osd_rx *out) {
    if (!i->channel_id || i->channel_id != tvsrc_status_channel(channel)) return 0;
    osd_rx r;
    memset(&r, 0, sizeof(r));
    snprintf(r.provider, sizeof(r.provider), "%s", i->provider);
    char t[40];
    if (i->has_snr) {
        /* bars: SNR 0..20 dB, signal -90..-30 dBm (relative values directly) */
        if (i->snr_abs) {
            num_de(t, sizeof(t), i->snr / 1000.0);
            snprintf(r.snr, sizeof(r.snr), "%.16s dB", t);
            r.snr_frac = frac(i->snr / 1000.0, 0, 20);
        } else {
            snprintf(r.snr, sizeof(r.snr), "%d %%", (int) (i->snr * 100 / 65535));
            r.snr_frac = (float) i->snr / 65535;
        }
    }
    if (i->has_signal) {
        if (i->signal_abs) {
            num_de(t, sizeof(t), i->signal / 1000.0);
            char *c = strchr(t, i18n_decimal()); /* whole dBm are enough */
            if (c) *c = 0;
            snprintf(r.signal, sizeof(r.signal), "%.16s dBm", t);
            r.signal_frac = frac(i->signal / 1000.0, -90, -30);
        } else {
            snprintf(r.signal, sizeof(r.signal), "%d %%", (int) (i->signal * 100 / 65535));
            r.signal_frac = (float) i->signal / 65535;
        }
    }
    if (i->status[0]) {
        r.level = !strcmp(i->status, "GOOD") ? 1 : !strcmp(i->status, "FAINT") ? 2 : 3; /* BAD, NONE */
    }
    if (i->has_unc && i->unc) snprintf(r.errs, sizeof(r.errs), "UNC %u", i->unc);
    else if (i->has_ber && i->ber) snprintf(r.errs, sizeof(r.errs), "BER %u", i->ber);
    if (i->no_access) {
        /* no key (tvheadend fork): the CA systems the channel offers */
        r.ca_failed = 1;
        snprintf(r.ca_via, sizeof(r.ca_via), "%.39s", i->ca_list);
    } else if (i->has_descr) {
        if (!i->caid && !i->ecmtime) {
            r.ca_failed = 1;
        } else {
            char cs[sizeof(i->cardsystem)];
            snprintf(cs, sizeof(cs), "%s", i->cardsystem[0] ? i->cardsystem : "CA");
            if (cs[0] >= 'a' && cs[0] <= 'z') cs[0] = (char) (cs[0] - 'a' + 'A'); /* cryptoworks -> Cryptoworks */
            snprintf(r.ca, sizeof(r.ca), "%.24s %04X", cs, i->caid);
            snprintf(r.ca_time, sizeof(r.ca_time), "%u ms", i->ecmtime);
            /* reader (OSCam), otherwise the path (newcamd, capmt ...) */
            if (i->reader[0]) snprintf(r.ca_via, sizeof(r.ca_via), "%.20s", i->reader);
            else if (i->protocol[0]) snprintf(r.ca_via, sizeof(r.ca_via), "via %.16s", i->protocol);
        }
    }
    snprintf(r.error, sizeof(r.error), "%.40s", i->error);
    *out = r;
    return 1;
}

void reception_no_access(int channel, const tvhstat_info *i, char *out, size_t n) {
    osd_rx r;
    size_t o = 0;
    out[0] = 0;
    if (i->ca_list[0]) o += (size_t) snprintf(out + o, n - o, "%s", i->ca_list);
    if (!rx_build(channel, i, &r)) return;
    if (r.signal[0] && o < n)
        o += (size_t) snprintf(out + o, n - o, "%s%s %s", o ? " \xC2\xB7 " : "", _("Signal"), r.signal);
    if (r.snr[0] && o < n) o += (size_t) snprintf(out + o, n - o, "%sSNR %s", o ? " \xC2\xB7 " : "", r.snr);
    if (i->status[0] && o < n) {
        const char *q = !strcmp(i->status, "GOOD")    ? _("Good")
                        : !strcmp(i->status, "FAINT") ? _("Weak")
                        : !strcmp(i->status, "BAD")   ? _("Bad")
                                                      : _("No signal");
        snprintf(out + o, n - o, "%s%s", o ? " \xC2\xB7 " : "", q);
    }
}

static tvhstat_info rx_last; /* the last reception state (also for the info window) */

static void show(int channel, const tvhstat_info *i) {
    osd_rx r;
    rx_last = *i;
    osd_set_rx(rx_build(channel, i, &r) ? &r : NULL);
}

/* reception as in the banner, with a quality line, and DVB ids below the logo */
void reception_info(int channel, player *pl) {
    const tvhstat_info *i = &rx_last;
    osd_rx r;
    int have = rx_build(channel, i, &r);
    if (have) {
        const char *q = !i->status[0]                 ? ""
                        : !strcmp(i->status, "GOOD")  ? _("Good")
                        : !strcmp(i->status, "FAINT") ? _("Weak")
                        : !strcmp(i->status, "BAD")   ? _("Bad")
                                                      : _("No signal");
        size_t o = (size_t) snprintf(r.quality, sizeof(r.quality), "%s", q);
        if (i->has_ber && o < sizeof(r.quality))
            o += (size_t) snprintf(r.quality + o, sizeof(r.quality) - o, "%sBER %u", o ? " \xC2\xB7 " : "", i->ber);
        if (i->has_unc && o < sizeof(r.quality))
            snprintf(r.quality + o, sizeof(r.quality) - o, "%sUNC %u", o ? " \xC2\xB7 " : "", i->unc);
    }
    char ids[48] = "";
    int onid, tsid, sid;
    if (player_dvb_ids(pl, &onid, &tsid, &sid))
        snprintf(ids, sizeof(ids), "%d \xC2\xB7 %d \xC2\xB7 %d", onid, tsid, sid);
    info_set_rx(have ? &r : NULL, ids);
}

void reception_tick(uint32_t want, int channel, const char *variant, player *pl) {
    static int last_channel;
    static char last_variant[64];
    static int told; /* that tvh sends another region: said so */
    if (channel != last_channel || strcmp(variant, last_variant)) {
        last_channel = channel;
        snprintf(last_variant, sizeof(last_variant), "%s", variant);
        told = 0;
    }
    tvhstat_watch(want);
    tvhstat_info ti;
    int changed = tvhstat_get(&ti);
    if (changed) show(channel, &ti);
    /* the region chosen cannot be had (its transponder, no free tuner): tvh sends another one */
    if (changed && ti.variant[0] && variant[0] && !strcmp(ti.variant_asked, variant) && strcmp(ti.variant, variant) && !told) {
        char t[192];
        snprintf(t, sizeof(t), _("%s is not available, this is %s"), variant, ti.variant);
        osd_message(t, 6000, 0);
        told = 1;
    }
    /* info window: with the reception, and once a second (the DVB ids of the PMT lookup come later) */
    static uint32_t info_at;
    if (info_visible() && (changed || SDL_GetTicks() - info_at >= 1000)) {
        info_at = SDL_GetTicks();
        reception_info(channel, pl);
    }
}
