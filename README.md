<p align="center"><img src="docs/logo.png" width="128" alt="TVF"></p>

<h1 align="center">TVF – TV Frontend</h1>

<p align="center">
A native <a href="https://tvheadend.org">TVheadend</a> client for LG webOS TVs.<br>
Live TV, programme guide, recordings, timeshift, teletext and HbbTV – with very fast channel switching.
</p>

<p align="center">
<img src="docs/screenshots/epg.png" width="49%" alt="Programme guide">
<img src="docs/screenshots/banner.jpg" width="49%" alt="Channel banner">
<img src="docs/screenshots/info.jpg" width="49%" alt="Programme info">
<img src="docs/screenshots/teletext.png" width="49%" alt="Teletext">
<img src="docs/screenshots/hbbtv.jpg" width="49%" alt="HbbTV red-button app">
<img src="docs/screenshots/radio.png" width="49%" alt="Radio: DAB with the station's slideshow">
<img src="docs/screenshots/skins.jpg" width="99%" alt="Four of the five skins: Modern, Glass, Contrast and Cinema">
</p>

## Features

- **Live TV** with channel banner (now/next, logo, audio and video details), channel groups,
  digits, previous channel; H.264, HEVC and MPEG-2 video.
- **Radio**: channels without a picture play their sound and show logo, name, RadioText (RDS;
  DAB radio through tvheadend: the dynamic label) and programme on a dark screen that moves now
  and then (OLED).
  RadioText Plus (RT+) and DL Plus: a station that tags artist and title in its RadioText (RT+) or
  in its DAB dynamic label (DL Plus - the radios of the SRG SSR send it so on satellite) gets them
  shown in bold above it ("artist – title"); a text that holds nothing besides them is then left
  out.
  The programme type of RDS (PTY, and the name a station gives it, PTYN) is a quiet line under
  the name ("Pop music", "News"); an alarm (PTY 31) shows red there and as a notice.
  With DAB from a tvheadend that uses libdvbdab 2.7 or later, the dynamic label is shown whole (a
  RadioText has 64 characters), and with a later one the slides of the station's slideshow take
  the place of the logo: the cover of the title that plays, the programme that is on, news -
  whatever the station sends. Both are read in the forms the RDS standard has for them (the DAB
  dynamic label message of UECP and the slideshow of RDS2, as libdvbdab 2.10 sends them) and in
  those of earlier versions of libdvbdab. Reading the earlier forms (the "dl" commands) is
  deprecated: a later release of TVF no longer reads them, and a tvheadend with libdvbdab before
  2.10 then shows the label as RadioText in parts and no slides.
  Traffic announcements (RDS TP and TA; with DAB from libdvbdab 2.12, which takes them from the
  announcements of DAB): "TP" after the name of a station that has them, and while one is on
  "Traffic announcement" under it. A station whose announcements another one carries (DAB: a
  cluster, BR24 and BAYERN 3 say) gets that one's PI in its RDS (EON); TVF then plays that
  station for the announcement and goes back when it is over, as a car radio does - setting
  "Traffic announcements of other stations" (default: switch over). With "Volume of traffic
  announcements" (+2 to +10 steps, default unchanged) TVF turns the volume up by so many steps
  while an announcement is on, and down again after it. The steps are presses of the volume
  keys: with the sound at an external device over ARC the TV cannot tell whether it took them.
  Switching to the other station needs our tvheadend fork ([below](#tvheadend-plain-or-our-fork)).
  DAB+ without loss: the AAC of DAB+ (frames of 960 samples) plays neither on the TV nor right
  in every player. tvheadend can pass it on as FLAC with a transcode profile whose source audio
  codec is "AAC with frames of 960 samples" (in our tvheadend fork with "DAB+ audio" set to
  AAC-LC and LATM); name that profile in the setting *Profile for radio*, and TVF plays radio
  channels through it and decodes the FLAC itself.
- **Skins**: how the screens look and how they are laid out comes from files, not from code
  ([docs/SKINS.md](docs/SKINS.md)). Five are included - Classic, Modern, Glass, Contrast and
  Cinema, the one used until another is chosen - and the settings switch between them as TVF
  runs, for all screens or for a group of them: the banner of one, the guide of another. With
  each of them the size of the lists (large type for a small screen or a far sofa, or more rows)
  and the hours the guide shows can be chosen, with the guide in view. Pictures of all five:
  [Skins](#skins).
- **Screen protection** for OLED panels: over a still picture (radio, pause, an open menu or
  teletext, no picture) the screen dims after 1 minute without a key - everything stays where
  it is, only darker - and after 5 minutes TVF switches the panel off; the sound goes on. Any
  key wakes it (that key does nothing else). Both times can be set: dim after 1 to 5 minutes,
  panel off after 1 to 15 minutes, each also off. While this protection is on, the TV's own
  screensaver is declined.
- **Uneven sources**: a radio station starts with a second of sound in reserve, so that sound a
  server hands on in bursts plays without gaps; and when a live picture runs with next to nothing
  in hand for a few seconds (an internet channel whose source delivers late), TVF holds it for a
  moment and fills up again - one short halt instead of many small ones.
- **Programme guide** as a time grid or now/next list, with programme details and a search in titles
  and descriptions.
- **Timeshift**: pause, jump ±30 s, back to live (uses tvheadend's timeshift).
- **Recordings**: schedule from the guide (also series), browse, resume where you stopped.
- **Teletext**, teletext and DVB **subtitles**, audio track selection (remembered per channel);
  the tracks are listed with codec and layout (`DD+ 5.1`, `AC-4 5.1.4`), and Dolby **AC-4** tracks
  (Dolby Atmos on La 1 UHD, Rai 4K) can be chosen on TVs that decode AC-4. With a tvheadend that does
  not pass AC-4 on over HTSP the channel then plays over HTTP, without timeshift, teletext and subtitles.
- **Regional variants** of a channel (ORF 2, the German third programmes) as a choice within the channel
  instead of many channels, remembered per channel; regional programmes are marked in the guide,
  which shows all regions one below the other on request (needs our tvheadend fork, [below](#tvheadend-plain-or-our-fork)).
- **All services** of the server, not only the channels made from them: by orbital position or network,
  grouped by provider, bouquet, name, transponder or programme type, filtered by kind, encryption and
  language. OK plays a service, and it can be made a channel from the list (needs our tvheadend fork,
  [below](#tvheadend-plain-or-our-fork)).
- **HbbTV** (red button) in a built-in browser, as on a regular HbbTV TV: the app of a channel starts
  with it, and the videos of its pages play with subtitles, the protected ones as well.
- **Reception**: what the tuners receive and how well, scans of networks and transponders, channels from
  the services found, and setting up networks, all on the TV instead of in tvheadend's web interface.
- **Magic Remote**: pointer and scroll wheel, long-press actions.
- **Phone as remote**: works with the remote app Kore on iOS and Android – TVF shows up
  there by itself.
- Interface in English and German; more languages can be added with a small JSON file.

## Skins

Each picture shows the guide as a list and as a time grid, the banner, the programme
information, a radio station with its slideshow and the settings. The stations and programmes
are made up.

<details><summary><b>Classic</b> - the first look of TVF: flat, dense, blue</summary>

<img src="docs/screenshots/skin-classic.jpg" width="99%" alt="Classic: guide list and time grid, banner, programme information, radio and settings">

</details>
<details><summary><b>Modern</b> - Classic's layout in IBM Plex Sans with teal</summary>

<img src="docs/screenshots/skin-modern.jpg" width="99%" alt="Modern: guide list and time grid, banner, programme information, radio and settings">

</details>
<details><summary><b>Glass</b> - rounded cards that let the picture through, Plus Jakarta Sans</summary>

<img src="docs/screenshots/skin-glass.jpg" width="99%" alt="Glass: guide list and time grid, banner, programme information, radio and settings">

</details>
<details><summary><b>Contrast</b> - black and lime, Archivo, large figures</summary>

<img src="docs/screenshots/skin-contrast.jpg" width="99%" alt="Contrast: guide list and time grid, banner, programme information, radio and settings">

</details>
<details><summary><b>Cinema</b> - dark and amber, Outfit, the programme large above the guide</summary>

<img src="docs/screenshots/skin-cinema.jpg" width="99%" alt="Cinema: guide list and time grid, banner, programme information, radio and settings">

</details>

## Status

TVF is a **developer app**: it is installed through the webOS Developer Mode, not through the
LG Content Store, and it uses system services that LG does not document for third-party apps.
A firmware update can therefore break parts of it.

**Currently tested on the LG OLED G4 (OLED77G4, webOS 25 and 26) and the LG OLED C8 (OLED77C8,
webOS 4.4).** Other models and webOS versions are untested.

## tvheadend: plain or our fork

TVF works with a plain TVheadend 4.3 or newer. Some of it needs the `main` branch of our fork,
[hctlnet/tvheadend](https://github.com/hctlnet/tvheadend): current upstream tvheadend with our
additions, built like tvheadend itself. With another tvheadend everything else works the same:

| Needs our fork | With a plain tvheadend |
|---|---|
| Regional variants of a channel as a choice within it, the regions in the guide | each region stays a channel of its own |
| The list of all services and bouquets | the list says that the server does not offer it |
| RadioText, RT+ and programme type of DVB radio stations that send their RDS inside the audio (MPEG audio, AAC) or in text sections | only RDS on a PID of its own |
| DAB radio from satellite: dynamic label, DL Plus, slideshow, traffic announcements, DAB+ without loss as FLAC | no DAB radio |
| Traffic announcements of other stations: switching to the station that carries them | no switching |
| Dolby AC-4 tracks over HTSP | over HTTP, without timeshift, teletext and subtitles |
| Instant zapping from muxes kept warm ([6.](#6-faster-channel-switching-optional)) | the picture comes with the next keyframe |
| HbbTV stream events (the subtitles of ARD's and ORF's HbbTV players) | no stream events |
| "Decryption failed" and a red "NO KEY" when a scrambled channel gets no key | "not responding" |
| Blind scan of a satellite with its spectrum, and a live view of it for aligning a dish (tuner with the Neumo driver) | scans of the transponders that tvheadend knows |
| The HbbTV proxy per channel in an *internal* channel tag | a *private* tag, which other clients of the user show as a group |

## What you need

- An LG webOS TV with Developer Mode.
- A PC with the [webOS CLI](https://webostv.developer.lge.com/develop/tools/cli-installation)
  (`ares-*` commands, needs Node.js).
- A **TVheadend 4.3 or newer** server and a tvheadend user for the TV; some features need our fork
  ([tvheadend: plain or our fork](#tvheadend-plain-or-our-fork)).
- To build TVF yourself: a Linux PC with the webOS toolchain (see below).

## Install

### 1. Prepare the TV

1. On the TV open the LG Content Store and install the **Developer Mode** app (an LG developer
   account is needed once; see LG's
   [Developer Mode guide](https://webostv.developer.lge.com/develop/getting-started/developer-mode-app)).
2. Open the app, sign in and switch **Dev Mode Status** and **Key Server** on; the TV restarts.
   The app now shows the TV's IP address and passphrase. The session expires after a while (the
   app shows the remaining time) – open the app and extend it, otherwise developer apps are removed.
3. On the PC register the TV once (`tv` is a name of your choice):

       ares-setup-device --add tv -i "host=<TV IP>" -i "port=9922" -i "username=prisoner"
       ares-novacom --device tv --getkey        # asks for the passphrase shown on the TV
       ares-device-info -d tv                   # check

### 2. Get the app

Build the `.ipk` yourself (see "Build" below) or use one that somebody built for you.

### 3. Install and start

    ares-install -d tv com.lsd.tvf_<version>_arm.ipk
    ares-launch  -d tv com.lsd.tvf

Updating is the same `ares-install` again; your settings are kept.
After a firmware update of the TV (seen with webOS 25 → 26) TVF may hang at its start spinner or not
start at all: remove it with `ares-install -d tv -r com.lsd.tvf` and install it again. The settings
are stored outside the app and survive this.
`ares-launch` does not restart a running app – use `ares-launch -d tv --close com.lsd.tvf` first.

### 4. Connect to TVheadend

Create a tvheadend user for the TV (Configuration → Users → Access Entries and Passwords) with
rights for streaming and for the video recorder (names vary slightly between tvheadend versions).
For timeshift, enable it in tvheadend (Configuration → Recording → Timeshift).

TVF looks for tvheadend in the network at the first start (tvheadend announces itself via
mDNS/Avahi, so it needs a tvheadend built with Avahi and a running `avahi-daemon` on the server):
if it finds exactly one server, it takes it; otherwise the settings page opens to choose one or to
enter the address. If the server refuses the login, the settings page opens at the user field.

In TVF **hold the red key** (a long press) for the settings page: *Search for servers* (OK, then
left/right picks a server found), or enter the server address yourself, then user and password.
Press *Save and restart*.

### 5. HbbTV

The browser for HbbTV, built from the [wpe-webos](https://github.com/hctlnet/wpe-webos) project, is part of
the package, so there is nothing else to install. It is what makes the package large: about 65 MB, and
135 MB on the TV.

The browser plays the videos of the HbbTV pages itself, the protected ones with the TV's Widevine. If a TV
has no Widevine library that fits, TVF uses the TV's own player instead. Should videos not play on your
TV, try the other player: *Settings → HbbTV → Videos*.

Until TVF 1.1 the browser was a package of its own, "TVF WebKit". TVF no longer needs it, and removing it
frees 130 MB on the TV:

    ares-install -d tv -r com.lsd.tvf.web

### 6. Faster channel switching (optional)

TVF works with a plain tvheadend. Our tvheadend fork adds *instant zapping*: tvheadend keeps chosen
muxes tuned and holds the last seconds of their whole transport stream in a ring buffer. Switching to
a channel on such a warm mux starts the stream at the last keyframe from the buffer instead of
waiting for the next one, and the picture comes up in about half a second (LG G4, satellite). TVF
needs no setting for it.

Use the `main` branch of [hctlnet/tvheadend](https://github.com/hctlnet/tvheadend): current
upstream tvheadend with our additions, among them the HTSP extensions that save TVF its PMT lookup,
instant zapping, DAB radio and T2-MI from satellite and the Neumo DVB driver API. It builds like
tvheadend itself; instant zapping is compiled in unless you pass `--disable-dvbbuffer`.

In tvheadend:

- Mark the muxes to keep warm: Configuration → DVB Inputs → Muxes, *Prebuffer (instant zapping)*.
- Optionally keep the last watched muxes warm too: Configuration → Stream → Instant Zapping,
  *Recently used muxes kept warm* (0 = off).
- Muxes are kept warm only while a client streams, and for 30 s after the last one stopped.
  Every warm mux then holds a tuner, with a low weight: recordings and viewers still get it when
  needed.

The fork can also choose the HbbTV proxy per channel: put channels into an *internal* channel tag
named `hbbtv-proxy <proxy URL>` (or `hbbtv-proxy direct`). TVF sends their HbbTV traffic through that
proxy, before the *Internet access* setting; Kodi and other clients do not see the tag. The tvheadend
user of the TV needs the right *Internal channel tags for HTSP* for this, or admin rights
(Configuration → Users → Access Entries, view level *Expert*). Details in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## Build

TVF is cross-compiled for the TV with the webOS buildroot toolchain.

1. Get the toolchain (`arm-webos-linux-gnueabi_sdk-buildroot`), for example from the
   [openlgtv/buildroot-nc4](https://github.com/openlgtv/buildroot-nc4/releases) releases. Unpack it to
   `/opt/webos-sdk/` and run its `relocate-sdk.sh` once. (Another location: set `WEBOS_SDK_PATH`.)
2. Install cmake (3.13 or newer) and git.
3. Build and package:

       git clone --recurse-submodules https://github.com/hctlnet/tvfrontend.git
       cd tvfrontend
       ./build.sh        # -> build/tvf
       ./package.sh <bundle>   # -> com.lsd.tvf_<version>_arm.ipk

   `<bundle>` is the browser for HbbTV, a directory that [wpe-webos](https://github.com/hctlnet/wpe-webos)
   builds, or `usr/palm/applications/com.lsd.tvf/web` from a released package (`ar x`, then `tar xf
   data.tar.gz`). Without it you get a small package that does all but HbbTV.

Optional settings (default server, build options, HbbTV network rules) are described in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## Using TVF

| Key | In live TV |
|---|---|
| CH+ / CH− or scroll wheel | Next / previous channel |
| Digits | Channel number; `0` = previous channel |
| OK | Show the channel banner; **hold** for the programme info |
| ↑ / ↓ or Back | Channel list and programme guide |
| ← / → | Timeshift: 30 s back / forward (pauses live TV) |
| Red | HbbTV; **hold** to close it, or (without HbbTV) for the settings |
| Green | Recordings |
| Yellow | Audio track, sound offset, subtitles and region |
| Blue | Teletext |

In the programme guide **click a programme with the pointer** to record it (or to cancel a timer).
Red/green scroll the guide by two hours, yellow switches between grid and now/next list, blue shows the
channel groups; **hold** yellow to search the guide; **hold** blue for the list of all services, and again to go
back. **Hold** OK to record from the selected channel; on a channel with regions it shows
a row for each region instead, where OK switches to the region and holding it records from it.
A phone with Kore can do the same and more (see below).

The HbbTV app of a channel starts by itself, like on an HbbTV TV. With the key layout *Standard* the
arrows, OK and Back stay with TVF until you press red, unless the app shows something that needs them, such as
a question about cookies: then they are its own until you have answered. With *Key layout → HbbTV first* in
the settings the app gets them whenever it asks for them. The colour keys belong to a visible app, and TVF's
functions move to long presses.
Radio stations carry HbbTV apps too (the ARD's their visual radio). With *Radio stations with an
HbbTV app → Radio screen (RDS)* such an app does not start by itself: TVF's radio screen shows,
and red opens the app.

### Kore on your phone

Open Kore, add a host and pick **TVF** from the list (or enter the TV's IP address, port 8080).
You get the channels with now/next (radio channels in Kore's radio section), the programme guide,
recordings and timers; you can switch
channels, play and schedule recordings and use the remote pad. Name, ports and an optional password
are on TVF's settings page. If the TV is in standby, Kore can wake it up: enter the MAC address of the
TV in Kore's settings of the host, and turn on *Turn on via Wi-Fi/LAN* on the TV.

### Settings

All settings are on the settings page (**hold red**). It opens in the list of its sections on the left:
↑ / ↓ show a section, OK or → goes into it, Back returns to the list and closes the page from there.

| Section | What it holds |
|---|---|
| General | Language, key layout, on-screen keyboard (QWERTY, QWERTZ, AZERTY; by default as on the TV), screen protection |
| Appearance | Size of the lists, hours the guide shows; OK chooses them with the guide in view |
| Skin | One for all screens, or another one for a group of them |
| TVheadend | Server search, address, ports and login, profile for radio, traffic announcements of other stations and their volume, radio stations with an HbbTV app |
| HbbTV | Internet access of the apps, device identification, the player for the videos |
| Reception | Opens a page for tuners, networks and scans; networks can be created, changed and deleted there. With our tvheadend fork also blind scan, with a dish positioner that TVF can control ([developer notes](docs/DEVELOPMENT.md#reception-and-scan)) also the dish, its stored places and the setup of a new satellite. Needs a tvheadend login with admin rights |
| Kodi remote (Kore) | Name, ports and login |
| Save | *Save and restart* |

Changed values show in another colour until they are saved. Skins and sizes are seen at once.

## Troubleshooting

- **The app disappears from the TV**: the Developer Mode session ran out. Open the Developer Mode app
  and extend it, then install again if needed.
- **No channels or a message that the server cannot be reached**: hold red and check address, ports
  and login; the TV and the server must be on the same network. *Search for servers* finds a
  tvheadend that announces itself via Avahi (in Docker only with host networking).
- **Nothing happens after `ares-launch`**: the app is already running – close it first
  (`ares-launch -d tv --close com.lsd.tvf`).
- **"TVF WebKit" is still installed**: that is the hidden browser add-on of TVF 1.1 and older, see
  [HbbTV](#5-hbbtv) for how to remove it.
- **A log without SSH**: `ares-launch -d tv com.lsd.tvf -p '{"log":"<PC IP>:5555"}'`, then on the PC
  `socat -u UDP-RECV:5555 -`.

## More

- [Developer notes](docs/DEVELOPMENT.md): build options, launch parameters, key details, settings,
  Kore interface, adding a language, testing without a remote, source layout, pitfalls.
- Third-party code, fonts and data: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Licence

TVF is free software under the **GNU General Public License, version 3 or (at your option) any later
version** – see [LICENSE](LICENSE). It is distributed in the hope that it will be useful, but
without any warranty.
