/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * What the system TVF is built for has, for the sources that all systems share. The values here are those of webOS; the
 * build of another system names a header of its own (TVF_PLATFORM_H) that defines what is
 * different there.
 *
 * Use the switches in ordinary conditions ("if (TVF_KORE)") where that is possible: the compiler then checks the code of all
 * systems and leaves out what does not apply.
 */
#pragma once

#ifdef TVF_PLATFORM_H
#include TVF_PLATFORM_H
#endif

/* ---- the settings that have an effect ---- */

/* the remote for a phone (kodi.c) */
#ifndef TVF_KORE
#define TVF_KORE 1
#endif
/* TVF can turn up the volume of the device for a traffic announcement */
#ifndef TVF_VOLUME
#define TVF_VOLUME 1
#endif
/* radio stations can be fetched with a stream profile of their own */
#ifndef TVF_RADIO_PROFILE
#define TVF_RADIO_PROFILE 1
#endif
/* the browser for HbbTV is TVF's own: it can take the names of other devices and hand videos to the player of the TV */
#ifndef TVF_OWN_BROWSER
#define TVF_OWN_BROWSER 1
#endif

/* videos of pages can also go to the player of the TV, and there is its DRM service (hbbmedia.c, hbbdrm.c) */
#ifndef TVF_TV_PLAYER
#define TVF_TV_PLAYER 1
#endif

/* ---- the device ---- */

/* the panel can be turned off; 0: the screen protection shows black */
#ifndef TVF_PANEL_OFF
#define TVF_PANEL_OFF 1
#endif
/* the usual remote has digits and coloured keys; 0: a held OK opens a menu with what they do */
#ifndef TVF_FULL_REMOTE
#define TVF_FULL_REMOTE 1
#endif

/* the media pipeline of a TV shows the picture, in a plane of its own behind the window. 0: smp_api does it in its own way,
 * for example within the window (ui_set_under in ui_sdl.h), and takes every codec as it is */
#ifndef TVF_VIDEO_PLANE
#define TVF_VIDEO_PLANE 1
#endif
/* flags of SDL for the window */
#ifndef TVF_WINDOW_FLAGS
#define TVF_WINDOW_FLAGS (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN)
#endif
/* the system shows what is behind the window through colours that are multiplied by their alpha already (1), or takes them
 * as LVGL leaves them (0) */
#ifndef TVF_WINDOW_PREMULTIPLIED
#define TVF_WINDOW_PREMULTIPLIED 0
#endif
/* the layer of the HbbTV page (ui_set_layer) is shown (1) or not (0), for a browser that draws by itself */
#ifndef TVF_LAYER_SHOWN
#define TVF_LAYER_SHOWN(on) ((void) 0)
#endif
/* TVF_SHOW_UI(argb, stride, x, y, w, h, last): the system puts the layers of the window together by itself. argb is the whole
 * user interface as LVGL leaves it, the rest is the part of it that is new, and with the last one it is complete. Without it,
 * SDL draws (ui_sdl.c) */
/* called with the window and its renderer once they are there; anything but 0 ends TVF */
#ifndef TVF_WINDOW_READY
#define TVF_WINDOW_READY(win, ren) 0
#endif
/* the actions volume and set_volume of the remote for a phone (kodi_actions) */
#ifndef TVF_PHONE_VOLUME
#define TVF_PHONE_VOLUME NULL, NULL
#endif

/* The browser for HbbTV is in the directory web next to the program (web_bundle in main.c). 1: without it, the package
 * com.lsd.tvf.web will do, in which the browser came until TVF 1.1 */
#ifndef TVF_WEB_PACKAGE
#define TVF_WEB_PACKAGE 1
#endif
/* Who the device is for HbbTV pages (hbbtv_ua_device in main.c): NULL = the TV from LG that TVF runs on, otherwise vendor
 * and model as in "Vendor; Model" */
#ifndef TVF_UA_DEVICE
#define TVF_UA_DEVICE NULL
#endif
/* ... and the browser, for the part of the user agent before that. NULL = TVF's own */
#ifndef TVF_UA_BROWSER
#define TVF_UA_BROWSER NULL
#endif
#ifndef TVF_VERSION
#define TVF_VERSION "" /* (the build of another system takes it from appinfo.json) */
#endif
/* The DRM modules are LG's variant of Chromium's and return samples for the secure path of the TV (cdm.cpp).
 * 0: Chromium's own interface, samples ready to play; TVF_WIDEVINE is then the path of the library */
#ifndef TVF_LG_CDM
#define TVF_LG_CDM 1
#endif

/* ---- the program ---- */

/* TVF_RES_DIR: the directory with TVF's files. Without it, "res" next to the program */
/* TVF_RESTART(params): starts TVF once more with these launch parameters, after its end. Without it, the program replaces
 * itself */
/* TVF_CRASH_HANDLER(): from here on, a crash notes its place in the log. Without it, main.c does that with signals */
/* the last thing before the end of the program */
#ifndef TVF_ENDED
#define TVF_ENDED() ((void) 0)
#endif

/* ---- network ---- */

/* two descriptors: what is written to the second wakes a poll() that waits for the first along with sockets */
#ifndef TVF_PIPE
#define TVF_PIPE(fds) pipe2(fds, O_NONBLOCK | O_CLOEXEC)
#endif
/* TVF_OWN_ADDRESS(ip, size, mac, size): the address of the device in the network and that of its network card, "" =
 * unknown. Without it, the list of the network interfaces tells (getifaddrs). */

/* ---- storage ---- */

/* the settings file is in this directory. It is writable for everyone, lies inside the app's jail and survives
 * reinstalling. The app folder is no place for it: ares-install replaces that folder (and on some TVs the app cannot even
 * create a file there). */
#ifndef TVF_DATA_DIR
#define TVF_DATA_DIR "/media/developer/temp/com.lsd.tvf"
#endif
#ifndef TVF_LOG_FILE
#define TVF_LOG_FILE "/tmp/tvf.log"
#endif
/* called with the path after the settings file was written */
#ifndef TVF_PREFS_WRITTEN
#define TVF_PREFS_WRITTEN(path) ((void) 0)
#endif

/* ---- variables that every thread has for itself ---- */

/* PER_THREAD declares a static one, MINE(name) is that of the calling thread. For a compiler without __thread the system
 * defines TVF_THREADS (how many threads there can be) and TVF_THREAD (the number of the calling one). */
#ifdef TVF_THREADS
#define PER_THREAD(type, name, value) static type name[TVF_THREADS] = {[0 ... TVF_THREADS - 1] = value}
#define MINE(name) name[TVF_THREAD]
#else
#define PER_THREAD(type, name, value) static __thread type name = value
#define MINE(name) name
#endif
