/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The only C++ file: StarfishMediaAPIs is a C++ class without a stable
 * ABI. Everything that depends on the generation stays here.
 *
 * Important: Feed() returns a std::string by value that is constructed in the
 * TV's libstdc++ and destroyed here - hence the __cxx11 ABI
 * (webOS 4+). The SDK's libplayerAPIs is only a link stub; whether a symbol
 * really exists only shows on the device. Optional methods are
 * therefore resolved via dlsym on the mangled name - weak references
 * do not work for this: in the program (no PIE) their address is the
 * PLT entry, never NULL, and the call would go nowhere (webOS 4, for example,
 * lacks getVideoRenderQueueLength).
 */
#include "smp_api.h"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <new>
#include <string>

#include <StarfishMediaAPIs.h>
#include <appswitching-control-block/AcbAPI.h>

extern "C" {
#include "log.h"
}

namespace {
/* optional methods, NULL = does not exist on this firmware */
struct opt_fns {
    bool (*notify_foreground)(StarfishMediaAPIs *);
    bool (*set_time_to_decode)(StarfishMediaAPIs *, const char *);
    bool (*set_play_rate)(StarfishMediaAPIs *, const char *);
    bool (*render_queue_length)(StarfishMediaAPIs *, int &);
    int64_t (*current_playtime)(StarfishMediaAPIs *);
    bool (*set_volume)(StarfishMediaAPIs *, const char *);
};

const opt_fns &opt() {
    static const opt_fns f = [] {
        opt_fns r{};
#define OPT_SYM(f, n) r.f = reinterpret_cast<decltype(r.f)>(dlsym(RTLD_DEFAULT, n))
        OPT_SYM(notify_foreground, "_ZN17StarfishMediaAPIs16notifyForegroundEv");
        OPT_SYM(set_time_to_decode, "_ZN17StarfishMediaAPIs15setTimeToDecodeEPKc");
        OPT_SYM(set_play_rate, "_ZN17StarfishMediaAPIs11SetPlayRateEPKc");
        OPT_SYM(render_queue_length, "_ZN17StarfishMediaAPIs25getVideoRenderQueueLengthERi");
        OPT_SYM(current_playtime, "_ZN17StarfishMediaAPIs18getCurrentPlaytimeEv");
        OPT_SYM(set_volume, "_ZN17StarfishMediaAPIs9setVolumeEPKc");
#undef OPT_SYM
        return r;
    }();
    return f;
}
} // namespace

/*
 * ACB (webOS 4, e.g. OLED C8 from 2018): webOS 5+ puts the video into an
 * exported SDL window (windowId in Load). webOS 4 does not know this - there
 * the app switching control block binds the pipeline (mediaId) to the
 * video plane and wants to be told about its state changes. libAcbAPI no longer exists on
 * webOS 25, hence dlopen only when needed.
 */
namespace {
struct acb_fns {
    decltype(&AcbAPI_create) create;
    decltype(&AcbAPI_initialize) initialize;
    decltype(&AcbAPI_setSinkType) set_sink_type;
    decltype(&AcbAPI_setMediaId) set_media_id;
    decltype(&AcbAPI_setDisplayWindow) set_display_window;
    decltype(&AcbAPI_setCustomDisplayWindow) set_custom_display_window;
    /* The SDK header only knows (acbId, payload); on the device (webOS 4.4),
     * however, the function writes a task number like setState - without a
     * third parameter to a random address (crash in createTask). A
     * surplus argument does no harm on ARM. */
    int (*set_media_video_data)(long, const char *, long *);
    decltype(&AcbAPI_setState) set_state;
    decltype(&AcbAPI_finalize) finalize;
    decltype(&AcbAPI_destroy) destroy;
};
acb_fns acb;
bool acb_on;
char acb_app_id[128];
smp_acb_opts acb_opts = {PLAYER_TYPE_MSE, 0, 1};

/* live picture window (HbbTV shrinks the TV picture), w = 0: full screen */
struct {
    int x, y, w, h;
} acb_rect;

/* set the video plane; w/h = video size (0 = not yet known) */
void acb_window(long id, int w, int h) {
    long task = 0;
    int r = -1;
    bool full = acb_rect.w <= 0;
    long ox = full ? 0 : acb_rect.x, oy = full ? 0 : acb_rect.y;
    long ow = full ? 1920 : acb_rect.w, oh = full ? 1080 : acb_rect.h;
    if (acb_opts.window == 0) r = acb.set_display_window(id, ox, oy, ow, oh, full, &task);
    else if (acb_opts.window == 1 && w > 0 && h > 0)
        r = acb.set_custom_display_window(id, 0, 0, w, h, ox, oy, ow, oh, full, &task);
    if (r != -1)
        mt_log("[acb] %ld: window (mode %d, %dx%d -> %ld,%ld %ldx%ld) -> %d", id, acb_opts.window, w, h, ox, oy, ow,
               oh, r);
}

void acb_event(long id, long task, long ev, long app_state, long play_state, const char *reply) {
    mt_log("[acb] %ld: task %ld, event %ld, app %ld, playback %ld %s", id, task, ev, app_state, play_state,
           reply ? reply : "");
}

void acb_state(long id, AcbAPI_PlayState st) {
    long task = 0;
    if (id && !acb.set_state(id, APPSTATE_FOREGROUND, st, &task)) mt_log("[acb] %ld: state %d rejected", id, st);
}

/* the pipeline of smp_acb_attach (only one: the HbbTV catch-up player) */
std::mutex foreign_mu;
long foreign_id;
int foreign_vw, foreign_vh;
bool foreign_loaded;      /* LOADED reported (smp_acb_loaded) */
int foreign_pending = -1; /* AcbAPI_PlayState requested before that, -1 = none */
} // namespace

struct smp_api {
    StarfishMediaAPIs *inner = nullptr;
    long acb = 0; /* 0 = without ACB */
    /* Play() already comes from LOADCOMPLETED, while Load() is still running. ACB
     * only accepts PLAYING after mediaId+LOADED, though (otherwise it releases the audio
     * only after ~7 s, and the picture waits that long): remember it until then */
    std::mutex acb_mu;
    bool acb_loaded = false;
    int acb_pending = -1; /* AcbAPI_PlayState, -1 = none */
    int vw = 0, vh = 0;   /* video size from VIDEO_INFO */
    bool ts = false;      /* the pipeline gets a transport stream (smp_api_set_ts) */
    bool acb_bound = false, loadcompleted = false; /* of a transport stream: LOADED needs both */
};

static void acb_request(smp_api *a, AcbAPI_PlayState st) {
    if (!a->acb) return;
    std::lock_guard<std::mutex> g(a->acb_mu);
    if (a->acb_loaded) acb_state(a->acb, st);
    else a->acb_pending = st;
}

extern "C" {

bool smp_api_acb_enable(const char *app_id, const smp_acb_opts *opts) {
    if (opts) acb_opts = *opts;
    if (acb_on) return true;
    void *h = dlopen("libAcbAPI.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        mt_log("[acb] libAcbAPI missing: %s", dlerror());
        return false;
    }
#define ACB_SYM(f, n) acb.f = reinterpret_cast<decltype(acb.f)>(dlsym(h, n))
    ACB_SYM(create, "AcbAPI_create");
    ACB_SYM(initialize, "AcbAPI_initialize");
    ACB_SYM(set_sink_type, "AcbAPI_setSinkType");
    ACB_SYM(set_media_id, "AcbAPI_setMediaId");
    ACB_SYM(set_display_window, "AcbAPI_setDisplayWindow");
    ACB_SYM(set_custom_display_window, "AcbAPI_setCustomDisplayWindow");
    ACB_SYM(set_media_video_data, "AcbAPI_setMediaVideoData");
    ACB_SYM(set_state, "AcbAPI_setState");
    ACB_SYM(finalize, "AcbAPI_finalize");
    ACB_SYM(destroy, "AcbAPI_destroy");
#undef ACB_SYM
    if (!acb.create || !acb.initialize || !acb.set_sink_type || !acb.set_media_id || !acb.set_display_window ||
        !acb.set_custom_display_window || !acb.set_media_video_data || !acb.set_state || !acb.finalize ||
        !acb.destroy) {
        mt_log("[acb] libAcbAPI incomplete (functions missing)");
        return false;
    }
    std::snprintf(acb_app_id, sizeof(acb_app_id), "%s", app_id ? app_id : "");
    acb_on = true;
    mt_log("[acb] on: player type %d, window mode %d, video data %d", acb_opts.player_type, acb_opts.window,
           acb_opts.video_data);
    return true;
}

void smp_api_set_rect(smp_api *a, int x, int y, int w, int h) {
    acb_rect.x = x;
    acb_rect.y = y;
    acb_rect.w = w;
    acb_rect.h = h;
    {
        /* the page's video element moves the catch-up picture too */
        std::lock_guard<std::mutex> g(foreign_mu);
        if (foreign_id) acb_window(foreign_id, foreign_vw, foreign_vh);
    }
    if (!a || !a->acb) return;
    std::lock_guard<std::mutex> g(a->acb_mu);
    if (a->acb_loaded) acb_window(a->acb, a->vw, a->vh);
}

long smp_acb_attach(const char *media_id, int player_type) {
    if (!acb_on || !media_id || !*media_id) return 0;
    AcbAPI_PlayerType t = static_cast<AcbAPI_PlayerType>(player_type >= 0 ? player_type : PLAYER_TYPE_VIDEO);
    long id = acb.create();
    if (!id) {
        mt_log("[acb] create failed");
        return 0;
    }
    if (!acb.initialize(id, t, acb_app_id, acb_event)) {
        mt_log("[acb] initialize rejected");
        acb.destroy(id);
        return 0;
    }
    long old = 0;
    {
        std::lock_guard<std::mutex> g(foreign_mu);
        old = foreign_id;
        foreign_id = id;
        foreign_vw = foreign_vh = 0;
        foreign_loaded = false;
        foreign_pending = -1;
    }
    if (old) smp_acb_detach(old); /* left behind by a session that did not end */
    bool sink = acb.set_sink_type(id, SINK_TYPE_MAIN);
    bool media = acb.set_media_id(id, media_id);
    {
        std::lock_guard<std::mutex> g(foreign_mu);
        acb_window(id, 0, 0);
    }
    mt_log("[acb] %ld: media server pipeline %s (player type %d) - Sink %d, Media %d, LOADED when loaded", id,
           media_id, static_cast<int>(t), sink, media);
    return id;
}

void smp_acb_loaded(long id) {
    if (!id) return;
    std::lock_guard<std::mutex> g(foreign_mu);
    if (id != foreign_id || foreign_loaded) return;
    long task = 0;
    int st = acb.set_state(id, APPSTATE_FOREGROUND, PLAYSTATE_LOADED, &task);
    mt_log("[acb] %ld: LOADED %d%s", id, st, foreign_pending >= 0 ? ", then pending state" : "");
    foreign_loaded = true;
    if (foreign_pending >= 0) acb_state(id, static_cast<AcbAPI_PlayState>(foreign_pending));
    foreign_pending = -1;
}

void smp_acb_playing(long id, bool playing) {
    if (!id) return;
    AcbAPI_PlayState st = playing ? PLAYSTATE_PLAYING : PLAYSTATE_PAUSED;
    std::lock_guard<std::mutex> g(foreign_mu);
    if (id == foreign_id && !foreign_loaded) foreign_pending = st;
    else acb_state(id, st);
}

void smp_acb_video_info(long id, const char *json, int width, int height) {
    if (!id) return;
    std::lock_guard<std::mutex> g(foreign_mu);
    if (id != foreign_id) return;
    foreign_vw = width;
    foreign_vh = height;
    if (acb_opts.video_data && json) {
        long task = 0;
        int r = acb.set_media_video_data(id, json, &task);
        mt_log("[acb] %ld: video data %dx%d -> %d", id, width, height, r);
    }
    acb_window(id, width, height);
}

void smp_acb_detach(long id) {
    if (!id) return;
    bool loaded = true;
    {
        std::lock_guard<std::mutex> g(foreign_mu);
        if (id == foreign_id) {
            loaded = foreign_loaded;
            foreign_id = 0;
            foreign_loaded = false;
            foreign_pending = -1;
        }
    }
    if (loaded) acb_state(id, PLAYSTATE_UNLOADED);
    acb.finalize(id);
    acb.destroy(id);
    mt_log("[acb] %ld: media server pipeline released", id);
}

void smp_api_video_info(smp_api *a, const char *json, int width, int height) {
    if (!a || !a->acb) return;
    std::lock_guard<std::mutex> g(a->acb_mu);
    a->vw = width;
    a->vh = height;
    if (acb_opts.video_data && json) {
        long task = 0;
        int r = acb.set_media_video_data(a->acb, json, &task);
        mt_log("[acb] %ld: video data %dx%d -> %d", a->acb, width, height, r);
    }
    acb_window(a->acb, width, height);
}

smp_api *smp_api_create(void) {
    smp_api *a = new (std::nothrow) smp_api();
    if (!a) return nullptr;
    a->inner = new (std::nothrow) StarfishMediaAPIs(nullptr);
    if (!a->inner) {
        delete a;
        return nullptr;
    }
    if (acb_on) {
        a->acb = acb.create();
        if (a->acb &&
            !acb.initialize(a->acb, static_cast<AcbAPI_PlayerType>(acb_opts.player_type), acb_app_id, acb_event)) {
            mt_log("[acb] initialize rejected");
            acb.destroy(a->acb);
            a->acb = 0;
        }
    }
    return a;
}

void smp_api_destroy(smp_api *a) {
    if (!a) return;
    if (a->acb) {
        acb.finalize(a->acb);
        acb.destroy(a->acb);
    }
    delete a->inner;
    delete a;
}

bool smp_api_notify_foreground(smp_api *a) {
    if (!opt().notify_foreground) return false;
    return opt().notify_foreground(a->inner);
}

const char *smp_api_media_id(smp_api *a) { return a->inner->getMediaID(); }

/* the rank of an element factory, for the whole process; rank >= 0 writes it when
 * it is `when` now. -1: no pipeline yet, or no such element */
static int factory_rank(const char *name, int when, int rank) {
    int r = -1;
    void *g = dlopen("libgstreamer-1.0.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (!g) return -1;
    auto inited = reinterpret_cast<int (*)()>(dlsym(g, "gst_is_initialized"));
    auto registry = reinterpret_cast<void *(*)()>(dlsym(g, "gst_registry_get"));
    auto lookup = reinterpret_cast<void *(*)(void *, const char *)>(dlsym(g, "gst_registry_lookup_feature"));
    auto get_rank = reinterpret_cast<unsigned (*)(void *)>(dlsym(g, "gst_plugin_feature_get_rank"));
    auto set_rank = reinterpret_cast<void (*)(void *, unsigned)>(dlsym(g, "gst_plugin_feature_set_rank"));
    auto unref = reinterpret_cast<void (*)(void *)>(dlsym(g, "gst_object_unref"));
    if (inited && inited() && registry && lookup && get_rank && set_rank && unref) {
        void *f = lookup(registry(), name);
        if (f) {
            r = static_cast<int>(get_rank(f));
            if (rank >= 0 && r == when) set_rank(f, static_cast<unsigned>(rank));
            unref(f);
        }
    }
    dlclose(g);
    return r;
}

void smp_api_set_ts(smp_api *a, bool ts) {
    a->ts = ts;
    /* decproxy before the first "RAW" pipeline (webOS 26) */
    if (ts) factory_rank("decproxy", 0, 300);
}

/* acb_mu held */
static void acb_ts_loaded(smp_api *a) {
    if (a->acb_loaded || !a->acb_bound || !a->loadcompleted) return;
    long task = 0;
    int st = acb.set_state(a->acb, APPSTATE_FOREGROUND, PLAYSTATE_LOADED, &task);
    mt_log("[acb] %ld: LOADED %d%s", a->acb, st, a->acb_pending >= 0 ? ", then pending state" : "");
    a->acb_loaded = true;
    acb_window(a->acb, a->vw, a->vh);
    if (a->acb_pending >= 0) acb_state(a->acb, static_cast<AcbAPI_PlayState>(a->acb_pending));
    a->acb_pending = -1;
}

void smp_api_loadcompleted(smp_api *a) {
    if (!a->acb || !a->ts) return;
    std::lock_guard<std::mutex> g(a->acb_mu);
    a->loadcompleted = true;
    acb_ts_loaded(a);
}

void smp_api_unloaded(smp_api *a) {
    /* the sound sink as it was (GST_RANK_PRIMARY) */
    if (a->acb && a->ts && factory_rank("audiosink", 0, 256) == 0)
        mt_log("[acb] %ld: the sound sink has its rank again", a->acb);
}

bool smp_api_load(smp_api *a, const char *payload, smp_event_fn cb, void *user) {
    if (!a->inner->Load(payload, cb, user)) return false;
    if (a->acb) {
        /* bind the pipeline to the video plane, filling the screen; report an
         * already requested Play()/Pause() only afterwards */
        std::lock_guard<std::mutex> g(a->acb_mu);
        long task = 0;
        const char *mid = a->inner->getMediaID();
        bool sink = acb.set_sink_type(a->acb, SINK_TYPE_MAIN);
        bool media = mid && acb.set_media_id(a->acb, mid);
        acb_window(a->acb, 0, 0);
        if (a->ts) {
            /* the TV knows a transport stream only when it has loaded: LOADED now is
             * refused ("Invalid Context"), and the picture is never shown */
            mt_log("[acb] %ld: mediaId %s - Sink %d, Media %d, LOADED when it has loaded", a->acb, mid ? mid : "?",
                   sink, media);
            a->acb_bound = true;
            acb_ts_loaded(a);
            return true;
        }
        int st = acb.set_state(a->acb, APPSTATE_FOREGROUND, PLAYSTATE_LOADED, &task);
        mt_log("[acb] %ld: mediaId %s - Sink %d, Media %d, LOADED %d%s", a->acb, mid ? mid : "?", sink, media, st,
               a->acb_pending >= 0 ? ", then pending state" : "");
        a->acb_loaded = true;
        if (a->acb_pending >= 0) acb_state(a->acb, static_cast<AcbAPI_PlayState>(a->acb_pending));
        a->acb_pending = -1;
    }
    return true;
}

bool smp_api_play(smp_api *a) {
    bool ok = a->inner->Play();
    if (ok) acb_request(a, PLAYSTATE_PLAYING);
    return ok;
}

bool smp_api_seek(smp_api *a, const char *millis) { return a->inner->Seek(millis); }

bool smp_api_pause(smp_api *a) {
    bool ok = a->inner->Pause();
    acb_request(a, PLAYSTATE_PAUSED);
    return ok;
}

bool smp_api_unload(smp_api *a) {
    bool ok = a->inner->Unload();
    if (a->acb) {
        std::lock_guard<std::mutex> g(a->acb_mu);
        if (a->acb_loaded) acb_state(a->acb, PLAYSTATE_UNLOADED);
        a->acb_loaded = false;
        a->acb_pending = -1;
    }
    return ok;
}
bool smp_api_push_eos(smp_api *a) { return a->inner->pushEOS(); }
bool smp_api_flush(smp_api *a) { return a->inner->flush(); }

bool smp_api_set_time_to_decode(smp_api *a, const char *payload) {
    if (!opt().set_time_to_decode) return false;
    return opt().set_time_to_decode(a->inner, payload);
}

static bool g_rate_refused; /* atomic */

bool smp_api_has_rates(void) { return opt().set_play_rate && !__atomic_load_n(&g_rate_refused, __ATOMIC_RELAXED); }

bool smp_api_set_rate(smp_api *a, double rate) {
    if (!opt().set_play_rate || !(rate > 0)) return false;
    /* in hundredths, without the locale's decimal separator */
    int r = (int) (rate * 100 + 0.5);
    char payload[80];
    std::snprintf(payload, sizeof(payload), "{\"playRate\":%d.%02d,\"audioOutput\":true}", r / 100, r % 100);
    bool ok = opt().set_play_rate(a->inner, payload);
    mt_log("[smp] SetPlayRate(%s) -> %s", payload, ok ? "ok" : "rejected");
    if (!ok) __atomic_store_n(&g_rate_refused, true, __ATOMIC_RELAXED);
    return ok;
}

bool smp_api_set_volume(smp_api *a, int percent) {
    if (!opt().set_volume) return false;
    /* as umediaserver's client sends it, whose plain setVolume() passes the duration 0, too */
    char payload[96];
    std::snprintf(payload, sizeof(payload), "{\"volume\":%d,\"ease\":{\"duration\":0,\"type\":\"Linear\"}}",
                  percent < 0 ? 0 : percent > 100 ? 100 : percent);
    bool ok = opt().set_volume(a->inner, payload);
    mt_log("[smp] setVolume(%s) -> %s", payload, ok ? "ok" : "rejected");
    return ok;
}

smp_feed_result smp_api_feed(smp_api *a, const void *data, unsigned size, int64_t pts_ns, int es, char *reply,
                             unsigned reply_len) {
    char payload[192];
    std::snprintf(payload, sizeof(payload), "{\"bufferAddr\":\"%p\",\"bufferSize\":%u,\"pts\":%lld,\"esData\":%d}",
                  data, size, (long long) pts_ns, es);
    std::string r = a->inner->Feed(payload);
    if (reply && reply_len) std::snprintf(reply, reply_len, "%s", r.c_str());
    if (r.find("Ok") != std::string::npos) return SMP_FEED_OK;
    if (r.find("BufferFull") != std::string::npos) return SMP_FEED_FULL;
    if (r.find("Pending") != std::string::npos) return SMP_FEED_PENDING;
    return SMP_FEED_ERROR;
}

int smp_api_render_queue_length(smp_api *a) {
    if (!opt().render_queue_length) return -1;
    int len = -1;
    if (!opt().render_queue_length(a->inner, len)) return -1;
    return len;
}

int64_t smp_api_current_playtime(smp_api *a) {
    if (!opt().current_playtime) return -1;
    return opt().current_playtime(a->inner);
}

} // extern "C"
