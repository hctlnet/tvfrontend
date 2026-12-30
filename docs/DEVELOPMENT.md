# TVF – developer notes

Technical notes for people who build, test or change TVF. The user-facing overview,
installation and usage are in the [README](../README.md).

## Build options

- `local.env` next to `build.sh` (not in the repository): `TVF_DEFAULT_TVH_HOST=<address>` makes
  that server the default until one is entered in the settings. Also `cmake -DTVF_DEFAULT_TVH_HOST=…`.
- `cmake -DTVF_PMT_FALLBACK=OFF`: leave out the PMT lookup for a tvh without the HTSP extensions
  (see the teletext entry under "Features in detail"); default ON.
- `res/hbbtv/egress.local.json`: own HbbTV egress rules (which channels or hosts go through which
  proxy; format in `res/hbbtv/egress.example.json`). `package.sh` packs it instead of
  `res/hbbtv/egress.json`, which sends everything directly.

## Features in detail

* Live TV as an HTSP subscription to tvh (`tvsrc.c`, IPTV channels too), zapping with CH+/CH−, digits (on release), 0 = previous channel. One HTSP connection per TV carries the metadata and the live subscription, like Kodi's pvr.hts (`src/net/htsp.c` routes the subscription's messages to the player)
* Channel banner: number, name, logo, now/next with progress, clock, video/audio track info
* Channel list/EPG: now/next and 3-hour grid, all groups, group selection
* Audio track selection (remembered per channel) and subtitles (teletext 777, DVB) via yellow
* Regional variants of a channel (tvheadend fork: `variants`, `variant` = the default of tvh and
  `variantEventsUpdated` of the channel): "Region" in the yellow menu, remembered per channel
  (`variant.<number>`), sent as `variant` with the subscription. tvh sends the programmes that differ
  from the default once (`getVariantEvents`); `tvsrc.c` builds the schedule of the region chosen from
  them and marks the regional programmes in the guide; the info window lists what the other regions
  show. OK long on such a channel in the guide shows a row for each region below it (`tvsrc_regions`),
  what all of them have dimmed; OK on a row switches to the region, OK long records from it. Recordings and series carry the region. If tvh cannot deliver it, it sends another one and
  names it at the start (`sourceinfo.variant`), TVF shows a hint
* Search in the guide (Yellow long in the channel list, `search.c`): a text typed on the on-screen keyboard
  (`osk.c`, shared with the settings page; here with accents in place of the signs of addresses) or one of the last
  searches (`search.recent` in the prefs), in the titles or, with Green, also in the subtitles and descriptions
  (`search.all`). tvh looks through its whole guide (HTSP `epgQuery`, with the text escaped, as tvh takes a regular
  expression) and names the programmes; `tvsrc.c` asks for the first 200 of them (`getEvent`), as a short word is in
  thousands. They are kept apart from the schedules, which would get gaps. OK on a programme switches to it if it
  runs, records it or its series, or looks for its other showings, which the recording dialog offers too. It finds
  the programmes of the channels, not those of their other regional variants
* All services (Blue long in the channel list, `svclist.c`, `svcsrc.c`; tvheadend fork: HTSP `getServices` and
  the bouquets): orbital position or network (Blue), grouping (Yellow), kind (Red), filters and "make a
  channel" (Green). A service plays as `htsp://host:port/s/<uuid>`. The view is kept in the prefs (`svc.view`).
  Any other tvheadend refuses the request; the list then says so
* Recording dialog (REC, Info/REC in the EPG): record/cancel, series
* Recordings (green): folders, scheduled, resume; recordings, timers and resume
  positions directly from tvh via HTSP (`tvrec.c`, positions as tvh `playposition`;
  if tvh refuses the write, they are kept on the TV); playback directly from `/dvrfile`,
  seeking via PCR samples of the file (`recindex.c`, time → byte)
* Teletext (blue), drawn with Bedstead: from an own page memory of the HTSP subscription
  (`sidedata.c`: `ttxdec.c`, `dvbsubdec.c` – C ports of the dvb-buffer decoders), filled
  with whatever tvh delivers (live or from the timeshift buffer). Teletext subtitle pages offered: those of the
  channel's PMT (teletext descriptor type 2/5). A plain tvh (without the HTSP extensions) sends neither the PMT
  nor the page of its TEXTSUB stream, nor component tags, the subtitling type of DVB subtitles, the
  initial teletext page or the audio description/receiver-mix flags of AC-3/AAC: TVF then opens the
  channel once briefly as HTTP stream with the pass profile, reads PAT/PMT with its stream demuxer
  (`pmtinfo.c`, merged into the stream list by `player_merge_pmt()`; same service, no second
  tuner). A tvh with the extensions needs no such lookup (TVF notices from the stream list), except
  for AC-4 (below).
  Pages the PMT does not announce are not offered, whatever their subtitle bit says: a shared
  teletext (ORF) carries it on other programmes' pages too, and Das Erste announces only its DVB
  subtitles (the bit is on 150 German, 799 Danish, 775 empty). Labels as for DVB: language,
  "(hard of hearing)" for type 5, "(teletext)". Build option `TVF_PMT_FALLBACK` (CMake,
  default ON) – OFF leaves the lookup out.
  Coloured keys: a page with FLOF links leads to those. Other broadcasters send TOP, a table of all their
  pages (page 1F0) with the titles of the groups and blocks (1F2, 1F3): there Yellow goes to the next group
  and Blue to the next block, Red and Green leaf through the pages, and TVF writes that into the last row if
  the broadcaster has left it empty. It takes effect once the table has come in whole, after a few seconds.
  Without either, Yellow goes to page 100 and Blue closes teletext
* MPEG-2 video (SD channels): the TV's pipeline takes no MPEG-2 pictures as an
  elementary stream (webOS 26: it knows the codec name, but has no caps for it,
  every `Feed()` fails). `tsmux.c` packs picture and sound into a transport stream,
  loaded with `"format":"TS"`. Three things differ from `"RAW"`: `Play()` only after
  LOADCOMPLETED; the frame times count from the first PCR; and before `Load()` the
  rank of the GStreamer element `decproxy` is set back (`smp_api_prepare_ts`), as a
  `"RAW"` pipeline sets it to 0 for the whole process.
* Audio: AC-3/E-AC-3/AAC/MP2 directly to the TV's decoder (MP2 as Starfish codec `MP3`;
  `MPEG` is refused). MP2 via minimp3 as PCM ran ~200 ms behind the picture on the G4 (the
  TV's PCM channel, not compensated); it stays for webOS 4 (ACB, not tried natively there)
  and with `"mpa":"pcm"`
* AC-4 (ETSI TS 103 190-2, in the PMT a private stream with the AC-4 descriptor or the
  registration `AC-4`) goes to the decoder as Starfish codec `AC4`, the sync frames as they
  are (`ac4Info`: format `SYNC`). Over HTSP it needs a tvheadend whose parser knows AC-4 (an
  older one leaves the stream out of the subscription). It is never chosen by itself - not
  every TV decodes it - only from the audio menu, and then remembered for the channel like
  any track. On the OLED G4 the decoder reports Dolby Atmos for the AC-4 tracks of La 1 UHD
  and Rai 4K (5.1.4) and hands it on over eARC
* AC-4 from a tvheadend without that parser (`livehttp.c`): for a channel with HEVC video and no
  AC-4 in the stream list TVF reads the PMT from the HTTP stream (`pmtinfo.c`) and offers the AC-4
  tracks found there, marked `HTTP`. When one is chosen this channel plays from
  `/stream/channelid/<id>?profile=pass` - without timeshift, teletext, subtitles, HbbTV and
  reception, which come with the HTSP subscription; any other track goes back to HTSP. The choice is
  remembered, once it has played, with the version of tvheadend (`audio.<number>`, field `http`): with
  the same version the channel then starts over HTTP at once, with another one over HTSP first, as
  that may have the parser. Two starts without a picture: back to HTSP. Not for a service without a
  channel and not with a regional variant chosen (the HTTP stream is that of the default). The user
  needs the right to stream over HTTP with the profile `pass`
* The audio menu and the banner name a track's codec in short with its layout: `DD 5.1`
  (Dolby Digital), `DD+ 2.0` (Dolby Digital Plus), `AC-4 5.1.4`, `AAC 2.0`. The layout is read
  from a frame of the track (`es_audio_info_parse`): over HTSP for every track (tvh sends the
  packets of all of them), in a file for the one that plays. `Atmos` is added when the TV's
  decoder reports it for the playing track (event `AUDIO_INFO`, `"immersive":"ATMOS"`)
* FLAC (HTSP only) is decoded by TVF (src/player/flac_pcm.c) into the TV's PCM channel:
  the AAC of DAB+ (frames of 960 samples) decodes neither on the TV nor right in every
  player, and tvh passes it on without loss as FLAC with a transcode profile whose source
  audio codec is "AAC with frames of 960 samples" (everything else is copied). Radio
  channels are subscribed with that profile: setting `tvh.radio_profile` ("Profile for
  radio", launch parameter `radioProfile`; for one run `tvhTest.radioProfile`). The
  decoder is the same byte for byte as FFmpeg's (tools/flactest)
* First picture after switching ~0.4–0.5 s (free-to-air), ~0.65–0.85 s (HD+);
  recording start/seek ~0.45 s

* Timeshift: tvh's own timeshift on the same HTSP subscription (pause/±30 s/live as
  subscriptionSpeed/Skip/Live; needs timeshift enabled in tvh, TVF asks for up to 2 h);
  IPTV channels have none. The launch parameter `"timeshift":0` disables it. The
  "−m:ss behind live" display stays visible while paused; during time-shifted
  playback it disappears 5 s after the last input (←/→/OK show it again).
* Magic Remote: pointer (pointing selects, click activates, progress bar in
  recordings with target time/dragging), wheel (lists, teletext pages, ±30 s, live channel ±1)
* Subtitle offset and sound offset (yellow menu; left/right in 25 ms steps, the wheel too; per
  channel, a channel without its own value takes the last one set; the sound offset shifts the
  time stamps of the audio fed, + = sound later, up to ±2 s, stored when adjusting ends),
  banner with synopsis and scrolling title
* Programme info window (long OK press in the live picture, from 0.6 s, with the
  Magic Remote pointer hidden): the banner
  enlarged upwards with title, subtitle, additional details (genre, episode, year,
  age rating, duration), the full long description and the image from the tvh EPG,
  if there is one; below the logo the reception as in the banner (provider, SNR and signal
  bars in the colour of the quality, a quality line with status, BER and UNC, the
  decryption) and the DVB ids (ONID · TSID · SID), updated while it is open;
  right/left switch between current ↔ next programme, up/down
  scrolls, REC records the programme shown, Back/OK/yellow close it. A short OK
  press keeps its old meaning but acts on release. TVF decodes JPEGs itself (stb, including
  progressive – LVGL's TJPGD only handles baseline)
* Reception info in the banner below the logo (tvh via HTSP): provider, SNR and signal
  as bars with value (colour = quality according to tvh: green good, yellow weak, red
  bad/no signal), descrambling as a box (card system and CAID), below that ECM
  time and reader or source. The source is tvh itself: the status messages of the
  live subscription (`sourceinfo`, `signalStatus`, `descrambleInfo`)
* A live stream that drops or fails to start (tvh restart, network, channel without
  reception) is reconnected, with a notice at the top ("is not responding – retrying
  in 4 s"); switching channels cancels a hanging request immediately. Dropped means:
  no message in the running subscription for 10 s (IPTV: no data for 8 s over
  HTTP), or no new picture for 10 s although data is arriving (picture watchdog; not
  for radio and pause) – then "picture frozen". Retries after 1, 2, 4, 8, then every 10 s
* The HbbTV app of a channel starts as soon as the channel shows its picture, and it is visible when
  it wants to be, as TS 102 796 asks for. Whether its keys are the app's at once or only after red is
  the key layout (see "Keys"). An app that the next channel signals as well goes on when the channel
  changes.
* HbbTV (red in the live picture) only in TVF's own renderer (WPE WebKit in the
  directory `web` of the package, see `package.sh`). The former overlay (HTML5 app
  `com.lsd.tvf.hbbtv` placed on top of TVF) is no longer supported.

## Launch parameters

Parameters (`ares-launch -p '{"key":value,…}'`): `log` (UDP target),
`debug` (UDP port for test commands, see below),
`lang` (UI language such as `de` or `en`, `auto` = TV menu language,
see "Languages"), `tvhUser`/`tvhPass`, `hbbtvEgress` (`rules`, `direct` or a proxy URL),
`webBundle` (path of a
WebKit bundle with `run.sh`, e.g. for testing a new build; `auto` = the
directory `web` of TVF's own package, without it the package `com.lsd.tvf.web`, in which the browser came
until TVF 1.1, or without that the old location
`/media/developer/temp/tvf-web-sdk/tvf-web-sdk-armhf`; both are remembered,
a remembered path without `run.sh` falls back to `auto`) – these setting
parameters are remembered like the settings page,
`dvrReadOnly` (1 = for tests: timers and resume positions are not written to tvh, only logged),
`tvhTest` (for tests: `{"host":…,"user":…,"pass":…}`, also `"htspPort"`, `"httpPort"`, `"radioProfile"` – tvh server and login of this run only,
nothing is saved; a member that is left out keeps the stored value, `"host":""` = no server,
then TVF searches the network as at the first start and shows the result instead of taking it;
`{host}` in the egress rules stays the stored server, where the proxies run),
`stats` (ms, player statistics), player tuning knobs: `ctype`, `margin`,
`vmax`/`amax`, `mpa` (Starfish codec name for MP2, default `MP3`, webOS 4 `pcm` = decoded by TVF), `alang`, `apid`,
`maxfps`, `fps`, `keymode`, `dump`/`dumpmb` (raw data capture via TCP).
Only for experiments on webOS 4: `alpha` (0 = window surface as SDL sets it up),
`acbtype` (ACB player type, default 10 = MSE), `acbwin` (0 = full-screen window,
1 = video size → full screen, 2 = none), `acbvdata` (0 = no video data to ACB).


## Keys

Two key layouts can be chosen in the settings ("Key layout"); the table shows
"Standard", the differences of "HbbTV first" follow below it.

| Key | Live | Channel list | Recording playback |
|---|---|---|---|
| CH+ / CH− | Channel ± | Group ± | Live TV, channel ± |
| Digits | Channel number (2 s), 0 = previous channel | – | Channel number |
| OK | Short: banner, with the banner visible/in timeshift pause/resume; long (0.6 s): programme info window | Switch to channel; long: recording dialog, on a channel with regions show/hide them | Pause/resume |
| ↑ / ↓ | Channel list | Select | +5 / −5 min |
| ← / → | Timeshift −30 s / in timeshift +30 s (live at the end) | Page | −10 / +30 s |
| Back | In timeshift: back to live, otherwise dismiss input/banner, otherwise channel list | Close | Recording list |
| Wheel | Channel ±1, in timeshift ±30 s | Up/down | ±30 s |
| Red | Short: HbbTV, long: settings | −2 h | – |
| Green | Recordings | +2 h | – |
| Yellow | Audio track / subtitles / region | Short: grid ↔ now/next, long: search | Audio track |
| Blue | Teletext | Groups | – |
| REC | Recording dialog | Recording dialog | – |
| Stop | Quit app | – | Recording list |

**HbbTV in both layouts:** the app that a channel signals as autostart starts right after the channel
change, visible as soon as it calls `show()`. What differs is who gets the arrows, OK and Back:

* *Standard*: they stay with TVF until red opens the app. From then on every key goes to the app that
  its keyset asks for, and the others go to TVF. When the app is closed or hides itself, all of them
  belong to TVF again. Before red it gets the arrows, OK and Back only while its keyset asks for them *and*
  there is something of it to see: this is how a question about cookies can be answered at once. The hints
  for red ask for the colour keys only, and there are apps that ask for the arrows with nothing on the screen,
  so TVF looks at the page every 0.4 s (`__tvfShows` in `res/hbbtv/labels.js`). With the first of these keys
  the viewer is in the app as after red, but only for as long as this lasts, and the digits stay with TVF.
  While TVF's banner covers the page, OK and Back only close the banner.
* *HbbTV first*: the app gets the keys of its keyset at once, as on an HbbTV TV.

Red always goes to the app first. If it is pressed before the autostart app has loaded, the app gets it
right after that. An app that never calls `show()` becomes visible with red. If a channel has no autostart
app, red starts the one that is only signalled as present, and it starts a closed app again. An app that
ends three times within 10 s of its start does not come back by itself on that channel.
CH+/CH-, the teletext key and Exit never go to an app (TS 102 796, table 12); Exit ends it, and the
autostart app of the channel starts again. Blue without teletext in the broadcast opens the digital
teletext of the channel, if there is one (5.3.4). Without a visible app green/yellow/blue open
recordings, audio and teletext directly (short or long), and a long red press opens the settings, also
while an app only shows its hint. Long OK opens the programme info window as long as the app does not take OK.

While a view of TVF covers the app, or the keys are TVF's, the window of the page has no focus: it gets
`blur`, and `focus` when it has the keys again (10.2.2.1).

While HbbTV is open in its own renderer, the colour keys belong to the HbbTV app:
short presses go to it (if its keyset requests them, otherwise only a hint is
shown), long presses (from 0.6 s) on green/yellow/blue open TVF's
recordings/audio/teletext, a long press on red closes HbbTV. webOS decides short/long
for red itself: held, no red key arrives, only scancode 453 (and webOS shows the
pointer; TVF hides it again, and with the arrow keys, which do not do that on webOS 4
after a long red press); TVF takes 453 as long red. The other colour keys come as down/up without
repeats; long fires after 0.6 s while still held. An open TVF window
(teletext, audio menu, recordings, EPG) gets the keys before the HbbTV app.

TV picture behind an HbbTV app (TS 102 796 6.2.2.6, A.2.4.1): the OIPF replacement
reports `video/broadcast` `stop()` and `setChannel(null)` (TV picture off),
`bindToCurrentChannel()` / `setChannel(channel)` (back), and starting an app by http(s)
URL (`createApplication`, broadcast-independent: no TV picture). TVF keeps this state
for the whole HbbTV session, across page loads and after the app's own videos, until
the app brings the picture back or HbbTV is closed – catch-up services no longer show the
running programme between their videos. `stop()` takes effect after 0.5 s: Anixe calls
`stop()` and `bindToCurrentChannel()` 40–70 ms apart whenever it moves the picture, and
restarting the subscription each time left ~0.4 s without picture. After
`bindToCurrentChannel()` the video rectangle is taken at the next frame, when the app has
sized the object (Anixe binds first, sizes afterwards).

With TVF's renderer (`features`: `video-hole`) the `video/broadcast` object carries
`tvf-hole` and its own layer, so the compositor cuts away everything below it, as on a TV:
backgrounds of elements that are not its ancestors too (Anixe's film list hid the picture
before). The plugin objects stay hidden by CSS, the broadcast object not (an invisible element
punches no hole). Older bundles: the clip-path / background approximation in `polyfill.js`.
The page's own `html` and `body` backgrounds stay as they are: the web view beneath them is
transparent, and a page that paints a colour means it (a catalogue in black text on white).

The channel object of `video/broadcast` carries the DVB ids (onid, tsid, sid; broadcaster
apps pick their content by them). A tvh with the HTSP extension sends them in the
`sourceinfo` of `subscriptionStart`; otherwise the PMT lookup (`pmtinfo.c`, build option
`TVF_PMT_FALLBACK`) reads them from PAT and SDT of the pass stream. They are reset with
every playback, so a recording's ids do not stay with the live channels after it.

The `video/broadcast` object follows the states of TS 102 796, table A.1 (unrealized, connecting,
presenting, stopped). Only an object that is bound to the channel decides about the picture and its
rectangle. Without one the picture is TVF's and fills the screen (annex H.2). `release()` and a new
page of the app give the picture back. TVF waits 2 s before it starts the channel again, because a
page often releases it to play a video of its own. `setChannel(null)` and an app that was started by
its http(s) URL are broadcast-independent (A.2.4.1): they cannot bind to the channel any more.

The keyset of an app is empty until the app sets it, and `keyset.value` says so, as 7.2.5 of the OIPF
DAE asks for; a broadcast-independent app starts with all keys. It belongs to the app: the next page
of the app finds it as the page before has left it, and so with `Application.visible`. There are pages that only set their keys after they have found 0 there, and others that
wait for red without ever setting any: these get red. An app that starts by itself gets the digits and the playback keys
after its first key (10.2.2.1). The Info key is not for applications (table 12).

An app that calls `hide()` keeps running (OIPF DAE 4.4.6; the page gets `visibilitychange`). The TV
has the keys and the whole picture again, red goes to the hidden app, and `show()` brings it back. If
the app takes no red while it is hidden, red starts it anew (6.2.4). An app that hides itself and still plays
a video of its own 1.5 s later is ended, because the video would have to run on unseen.

`createApplication()` leaves the calling app in place until the first page of the new one is there. If that
does not load, or the server answers with an error status, the calling app goes on and gets
`ApplicationLoadError` (6.2.2.11).

On a channel change (figure 13 of TS 102 796) an app goes on if the new channel signals it as well and it is
not bound to its service; otherwise it ends, and the autostart app of the new channel starts. Each new version
of the AIT is judged by figure 14: an app that is no longer in it, or has the control code KILL, ends. In
timeshift only apps run whose AIT allows it (`application_recording_descriptor`, 6.2.2.4).

Subtitles: A/V objects take EBU-TT-D documents from their `<param>` elements (A.2.5.3) and the subtitles
within a DASH stream (dash.js draws them), both as components of type 2. A `<track>` of an HTML5 video may be
such a document, too (`res/hbbtv/ttml.js`). WebKit's own DASH player, which plays a manifest given to
`<video src>`, shows none. Nothing is selected by itself.

Volume: `setVolume()` of an A/V object and `volume`/`muted` of a media element apply to the sound of the page.
`setVolume()` of the broadcast object lowers the sound of the TV picture, on the decibel scale of
10.2.12. Neither touches the volume of the TV itself, and the sound of the TV picture is back to full as soon as
the page releases it, changes or closes.

The page also gets the running and the following programme with their parental rating, the search in the
known events of the channel (`oipfSearchManager`), and the country that is set on the TV.

The OIPF replacement differs from the standards in these points:
* `getSIDescriptors()` returns null, and `programmeID` is undefined, because HTSP does not carry them.
* `setChannel()` to a DVB triplet only finds the current channel. For all others it reports error 5.
* The video codec of a component is named as tvheadend names it, and `encrypted` is always false.
* `bindToCurrentChannel()` while a video of the page is still playing stays in "connecting"; it does
  not report an error.
* `requestAccessToDistinctiveIdentifier()` always refuses.
* `xmlCapabilities` leaves out MPEG-2 transport streams over HTTP, the synchronisation (`sync_tl`), HDR in
  DASH, which has not been tested, and `audio_system`, as the TV does not say how its sound goes out.
  With Widevine every video profile names that DRM system, although clear videos play as well: a widespread
  player library takes a profile without `DRMSystemID` for support of all DRM systems and would then
  choose PlayReady, which WebKit does not have.
* There is no `createMediaSynchroniser()` and no `createCSManager()`, and `isObjectSupported()` says so.
  tvheadend starts the time stamps of a channel anew, so the time line of the broadcast is not known here.
* Applications and files in the DSM-CC object carousel are not available, as HTSP does not carry it.

Selecting the current channel again (channel list, EPG, digits) does not restart
it as long as it is playing cleanly – only the banner appears (in timeshift
playback stays time-shifted). If the stream has dropped, has no picture yet, or
a recording or HbbTV playback is running, it is restarted as before.

Wheel and pointer while HbbTV is open: the wheel never changes the channel. If the
page declares pointer support (`keyset.supportsPointer = true`, OIPF DAE 7.2.5.2),
it receives pointer, click and wheel as real mouse events (page coordinates
1280x720); otherwise a click acts as OK and the wheel as ↑/↓, provided its keyset
requests navigation (otherwise they have no effect).

The Magic Remote of the 2024 models has no play/pause or fast-forward/rewind keys; it does
have Info and EPG, but webOS keeps both for itself (they never reach the app and
cannot be remapped). The code for these keys stays for other remotes/keyboards.
Unknown keys are logged with their scancode.

## Settings

A long red press opens the settings page, in both key layouts (while no HbbTV app is in
front: one that started by itself and shows only its hint does not count). The keys start in the list of the sections on the left:
up/down show a section at once, OK or right goes into it; Back (or left on a row without
a choice) returns there, Back in the list closes the page. Up/down select a row, OK or
left/right change a choice, OK on a text row opens an on-screen keyboard and on a port a
number pad (arrows + OK, the remote's digits type directly, Back discards). Changed
values are shown in yellow; "Save and restart" writes them to the settings file and
restarts TVF in place (same process, the launch parameters except the setting ones are
kept), closing the page or Cancel discards.

| Setting | Default | Notes |
|---|---|---|
| Language | Automatic (TV) | every `res/lang/*.json` plus English |
| Skin, Skin of the banner | Classic, As the others | look and layout of the screens (`res/skins`, see [SKINS.md](SKINS.md)); take effect without the restart |
| Key layout | Standard | HbbTV starts by itself in both. Standard: arrows, OK and Back after red, or while the app shows something that needs them; HbbTV first: at once (see "Keys") |
| On-screen keyboard | Automatic (TV) | QWERTY, QWERTZ or AZERTY; automatic: the TV's own keyboard in its menu language, else its first one (webOS `localeInfo.keyboards`), and the language of TVF if the TV tells none |
| Search for servers | – | OK: mDNS query for `_htsp._tcp` (tvh's Avahi announcement, `mdns.c`), 1.5 s; left/right picks a server found and fills address and ports |
| TVheadend server address, HTTP/HTSP port | – (build option `TVF_DEFAULT_TVH_HOST`), 9981, 9982 | without an address TVF searches at the start: exactly one server is taken (restart), else the page opens |
| User, password | – | tvh login for HTSP and streams (password masked); a refused login (tvh `noaccess`, not the connection limit) opens the page here once per start |
| Internet access (HbbTV) | Rules per channel | `egress.json`; or direct, or one fixed proxy – for the channels without a proxy tag from tvh |
| Tuners, networks and scan | – | OK opens the page for reception and scan (see "Reception and scan") |
| Address of the dish positioner | – | `host[:port]` of a positioner with a web API; without it the page has no dish and TVF asks nobody |
| Videos (HbbTV) | Automatic | the browser plays them itself, or LG's own player does; automatic: the browser, if it can also play the protected ones on this TV (see "Testing without a remote") |

The proxies and the channel → proxy rules (`egress.json`, empty by default, own
rules from `res/hbbtv/egress.local.json`, see "Build options") are not editable on the TV.

Proxy per channel from tvh channel tags (`tvsrc.c` → `egress.c`): a tag whose name
starts with `HbbTV-Proxy` (any case) assigns its channels a proxy – the rest of the
name (`hbbtv-proxy http://192.0.2.10:8906`, `hbbtv-proxy 192.0.2.10:8906`,
`HbbTV-Proxy DE` with an `egress` name, `hbbtv-proxy direct`) or, if set, the tag's
icon field. Write `host:port` without `http://` there: tvh turns a URL in the icon
field into an `imagecache/<n>` link over HTSP. The tag wins over the *Internet
access* setting, which applies to the channels without one; with *Rules per
channel* only the host exceptions (`overrides`) of `egress.json` come first. TVF
gets the tag over HTSP (tagAdd: name, icon, members) and does not show it as a
channel group. TVF reads the proxy tags on the HTTP requests of the HbbTV page, its
videos and licences (the WebKit page always goes through TVF's relay, also with a
fixed proxy).

Which tags reach TVF:

- **tvheadend fork `hctlnet/tvheadend`** (in `main`):
  make the tag *internal*. TVF asks for internal tags (`internalTags` in
  `enableAsyncMetadata`, `htsp.c`); tvh sends them only to clients that ask, so Kodi
  and other HTSP clients see neither the tag nor any change to their channels and
  groups. Internal tags are never shown as channel groups in TVF. The user that TVF logs in with
  needs the right *Internal channel tags for HTSP* in an access entry, or admin rights. Without it,
  tvh leaves the tags out and only says so in its debug log; TVF then logs `no channel rule` for the
  channel, and its HbbTV traffic goes out directly.
- **plain tvheadend**: internal tags are not sent over HTSP. Mark the tag *private*
  instead and allow it in the TV user's access entry; keep in mind that tvh merges
  all access entries matching user *and* address, and that other clients of that
  user see the tag as a group.

With HTSP the HbbTV AIT comes from the subscription too: tvh sends the AIT PID as a
stream of type `HBBTV` whose packets are the raw AIT sections (without CRC);
`sidedata.c` parses them (`local:ttx/hbbtv`).

HbbTV stream events (DSM-CC stream descriptors, ETSI TS 102 809): the tvheadend
fork (`hctlnet/tvheadend`, in `main`) sends a PID of
stream type 0x0C as a stream of type `DSMCC` whose packets are the raw stream
descriptor sections (table 0x3D). `sidedata.c` passes each new version of a stream
event once to the page (`__tvfSE`, `hbbweb.c`), the OIPF replacement to the
listeners of `addStreamEventListener`, which an object only accepts and keeps while it presents
the channel or is stopped (TS 102 796 8.2.1.1) - the event names come from the stream event
description file (XML, fetched over HTTP); StreamEvent objects in the object
carousel (`dvb:` URLs) answer with status "error". ARD's HbbTV player takes its
subtitles this way (`sevent.xml`, event `subtit`), ORF sends subtitles as stream
events too. With a plain tvheadend no events arrive, as before.

Scrambled channel without a key: tvheadend holds the start until audio/video can be
decoded, so a client sees nothing - no start, no status, no AIT. TVF asks the fork
(`hctlnet/tvheadend`, in `main`) with the subscribe options
`earlyStart` and `reportNoAccess` (a plain tvheadend ignores them): the start comes after
a second anyway (AIT and teletext run, the HbbTV app starts), its CA streams carry their
CA system (`caid`, `caname`), and the status "No access" comes with subscriptionError
`scrambled` (`tvhstat.c`). After 2 s of it without a picture TVF says "decryption
failed" instead of "not responding", with the CA systems and the reception in a second
line; the banner's decryption box turns red ("NO KEY") with the CA systems below it. The
picture watchdog retries after 10 s as for any channel without a picture. When tvheadend
gives up on the descrambler it restarts the service every few seconds: each new start of
the same channel keeps the reception values, and the HbbTV app starts when the AIT arrives.
If TVF cannot reach the server, the message says to hold red for the settings.

## Reception and scan

Settings, "Reception", opens a page (`src/ui/server.c`) for what otherwise needs
tvheadend's web interface. It works over tvheadend's HTTP API with the login of TVF, and
these calls need **admin rights**; without them the page says so. It shows only the areas
the server has the calls for:

| Area | tvheadend | What it does |
|---|---|---|
| Tuners | any | what each tuner receives and for whom, C/N, level, data rate, errors; OK shows one large, with the last 60 seconds of a tuner that is held for it (Satfinder) or the last 5 minutes otherwise |
| Networks and scan | any | networks, their transponders and services; scan of a network, a transponder or all failed ones, with the progress; OK on a service plays it, green makes a channel of it; networks are created, changed and deleted, and assigned to tuners |
| Blind scan | our fork | the spectrum of the last blind scan with the carriers and the transponders of the network, a new blind scan, tuning of carriers that are not in the network, and a live view for aligning a dish |
| LNB alignment | our fork, not in its `main` branch yet | the frequency error of an LNB, measured with one reference transponder in each band |
| Dish | any | where the dish points and turns to, its stored places, and setting up a new satellite; needs the address of the positioner |

Nothing that takes a tuner or can turn the dish starts without a question, and the question
says who is receiving something from the server at the moment. Until its window is there,
the page swallows the keys, so that the answer belongs to the row it was asked for.

The live picture of TVF itself is a viewer like any other: it can hold the very tuner or the
position of the switch that a scan or a live view needs, which then waits or is refused. So
TVF stops its picture before anything starts that takes a tuner (the question says so), begins
0.6 s later, when tvheadend has let go of the tuner, and shows the channel again when the page
is closed (`live_on` and `live_hold` of `server_actions`, `rx_live_off` in `main.c`). It goes on
where no tuner is involved: a scan of an IPTV network, a live picture from the internet. Another
TV is never stopped.

While tvheadend works, the page shows it large, with something that moves: "Scan runs" with
the number of transponders done, or the part of the blind scan, with a light that goes through
the polarisation being swept. Transponders can also wait for a scan for a long time, when no
tuner reaches their satellite; that is only a number at the top. The difference is
tvheadend's subscription `scan` (networks) and `scan_state` 3 (transponders). A scan started on
the page that gets no tuner says that it waits for one.

Keys of the page: up/down select, OK or right goes in, Back or left goes out, channel +/- turn
a page. The colour keys are shown at the bottom: on the tuners red resets the error counters;
on the transponders red holds a tuner on the selected one (Satfinder), green scans, yellow
filters, blue shows the place in the spectrum; blue on a network opens its spectrum, yellow
creates a network, red changes or deletes the selected one. In the spectrum left/right select a
carrier, up/down the polarisation, channel +/- zoom, blue shows everything, green goes to the
next carrier that is not in the network, OK lists what can be done with it, red starts or stops
a blind scan and yellow opens the live view. In the live view left/right move, up/down change
the width, channel +/- go to the next transponder, yellow changes the polarisation, green
switches the C/N on or off and red forgets the best values.

- `src/net/tvhapi.c`: the API calls (JSON, answers on the main thread). An error is one of
  `noaccess`, `unknown` (the server does not have the call), `refused`, `offline`.
- `src/net/muxhold.c`: holds a tuner on a transponder by reading `/stream/mux/<uuid>` until
  the view is closed. tvheadend answers only with the first data, which may take as long as
  the dish turns: the wait is a minute, not the 8 s of other requests.
- In the background TVF asks for nothing here, and lets go of the tuners of the Satfinder and
  the live view (`server_pause`). A scan or a blind scan goes on, that is tvheadend's work.
- A tvheadend without `mpegts/mux/scan` gets the scan of transponders as its own web
  interface does it: `idnode/save` with `scan_state` 1.
- `src/ui/spectrum.c`: spectrum and live view. The live sweeps come over `/comet/poll`; the
  server ends the live view 15 s after the last request for it. The C/N comes from a
  second tuner; while none is free, the page asks for one again every 5 s, because tvheadend
  keeps the transponders of its last viewer tuned for half a minute.
  Through Unicable a tuner only gets a user band: the server names the widest window in
  `span_max`, and the page offers no wider one. A server without this value has no limit.
- `src/ui/dish.c`: the positioner: its state (`GET /api/status`), its stored places
  (`GET /api/satellites`), and the commands (`POST /api/goto`, `/api/stop`, `/api/satellite`,
  `/api/satellite/delete`). While the dish turns, a small picture of it lies above the live
  picture that waits for it, and above a scan.
- `src/ui/setup.c`: the pages that change something, described below. `src/net/tvhconf.c`
  reads the tree of the tuners (`hardware/tree`) and changes what a tuner receives.

### Networks, places of the dish, new satellites

- **A network** (yellow or red on the networks): only what was changed is sent. A list of
  transponders to begin with is offered if the server has any (`dvb/scanfile/list`). "Received
  through" lists every place a tuner can receive a network through: the tuner itself, the ports
  of a Unicable switch, the positions of an advanced satellite configuration. OK adds or takes
  away the network; green makes a new position like the selected one, if the positioner has a
  stored place for the satellite.
- **A new position** (`tvhconf_copy`) takes an unused one ("Position #n") or makes the list one
  longer, then copies switch, LNB with its correction, and rotor from the position it is to be
  like. The network is entered and the position enabled only in the last step, so that a copy
  that breaks off receives nothing.
- **A position that is given up** (`tvhconf_free`, offered when its only network is deleted) stays
  in the list as an unused one, switched off. The list is never made shorter: tvheadend takes away
  the position added last then, and `hardware/tree`, which is sorted by name, does not tell which
  one that is.
- **Stored places** (OK on the dish): turn there and adjust in steps of 1 to 25 counts, store,
  rename, delete. Storing over a place shows the counts so far and now, and keeps the
  polariser angles of the place: the positioner would replace them by its defaults. It stores
  only while the dish stands still. A deleted place can be put back until the page is closed.
- **New satellite** (first row there) asks for the position in the sky and proposes the rest: a
  free number between those of the neighbours (else any free one, even ones first), and the
  tuner position nearest to it as the one to be like. The positioner works out where to turn;
  the dish is then adjusted by hand. Only the last question stores and creates anything: first
  the place, then the network, then the position of the tuner. If a step fails, the page says
  what was done, and the next try goes on from there. Afterwards a blind scan is offered.
- **The live view while adjusting** (blue, our fork) uses the network of the place, or for a
  new satellite the network it is to be like: only the switch and the LNB matter, the dish stays
  where it is. Without known transponders it shows the level of the strongest signal in the
  window above the lowest instead of the C/N.
- **Deleting** a network or a place takes two questions, each with "Cancel" selected. The first
  says what goes with it, the second is the confirmation.
- tvheadend remembers where it sent the dish and does not send it there again. It does not
  notice when TVF turns the dish, so the page says so when it is left. After a live view
  tvheadend sends the dish in any case.

The transponder list shows the C/N of the last scan, with a server that tells it for each way
(fixed dish / motor); a value in brackets was measured without a FEC lock. "Nothing found" and
"no lock" are what the receiver reported, not that there is no carrier.

On a PC `tools/uitest/faketvh.py` stands in for the server and the positioner (made-up
networks, scans, a blind scan, a dish that turns), so nothing has to be received or turned:

    python3 -I faketvh.py &
    UITEST_TVH=127.0.0.1:19981 UITEST_DISH=127.0.0.1:19981 \
        ./build/uitest ../../res grid.json shots/a server wait:900 shot DOWN RIGHT OK wait:900 shot

Its header lists the variants: a plain tvheadend, a user without rights, a login, nobody
receiving, a second tuner that is busy at first, transponders that no tuner can scan, a step of
the setup that is refused, a positioner that is not sure of its position. The step `live:1` of
uitest makes the live picture one that takes a tuner.

## Kore (Kodi remote)

TVF itself answers Kodi's JSON-RPC (`src/app/kodi.c`), so Kore controls the TV
directly: HTTP on port 8080
(`/jsonrpc`, `/image/…` = logos and programme images from tvh's image cache, only
those) and TCP on port 9090 (JSON-RPC plus the notifications `Player.OnPlay`,
`OnPause`, `OnResume`, `OnStop` and `Application.OnVolumeChanged`). TVF announces itself via mDNS like a Kodi
(`_xbmc-jsonrpc-h._tcp`, `_xbmc-jsonrpc._tcp`, `src/net/mdns.c`), so Kore's search
finds it under its name. It does so once a minute, as Kore on iOS stops searching after the
first answers and then lists only what the phone had already heard of; manually: the TV's IP address, HTTP port 8080, TCP port
9090. Name, ports, user and password are on the settings page ("Kodi remote (Kore)",
empty port = off).

User/password (empty = no sign-in): HTTP (`/jsonrpc` and `/image/`) then requires
Basic authentication like Kodi's web server (enter the same in Kore's host settings),
otherwise 401. Kodi's TCP protocol has no sign-in, so TVF accepts TCP connections only
from addresses that have signed in over HTTP (Kore does that when adding the host and
when loading logos); the list is kept in the settings file (`kore.trusted`, at most 16
addresses) and dropped when user/password change.

Web pages cannot use the interface: like Kodi, `POST /jsonrpc` needs `Content-Type:
application/json` (otherwise 415); a request with an `Origin` header is refused (403)
unless the origin is a private IPv4 address, an IPv6 address, a name without a dot or a
`.local` name; `GET /jsonrpc?request=…` runs only queries (`*.Get*`, `JSONRPC.Ping`,
`Version`, `Introspect`); on TCP anything but JSON values drops the connection. Limits:
16 KiB HTTP header, 256 KiB per request, 32 MiB unread replies per client, 256 queued
requests.

Waking: Kore can switch the TV on with Wake-on-LAN (TV setting "Turn on via Wi-Fi/LAN" must be
on) once its MAC address is entered in Kore's settings of the host. (TVF answers `XBMC.GetInfoLabels`
`Network.MacAddress`, but Kore does not ask for it.) TVF keeps running while the TV is off ("Active Standby"); it watches the power
state (`com.webos.service.tvpower/power/getPowerState`) and the foreground app. If a
Kore request (Kore polls every few seconds while connected) arrives within 30 s of
the TV being switched on and another app is in front, TVF brings itself to the front
once (`applicationManager/launch` of itself). A channel change from Kore (Player.Open
of a channel, Player.GoTo, channel ±) or playing a recording from Kore always brings
TVF to the front. Debug command `TVON` simulates the switch-on for tests.

What Kore sees and can do: channel groups and channels with now/next and logos,
the EPG per channel (with timer marks and programme images), recordings (resume
position, watched) and timers; switch channels, play a recording (resumes), pause,
seek (recordings; pause in live TV = timeshift), stop (recording → live TV), schedule
or cancel recordings and series (PVR.AddTimer/DeleteTimer/ToggleTimer/Record, result
from tvh), and the remote pad/keys (`Input.*`, `Input.ExecuteAction`: arrows, OK,
back, info, colour keys, digits, channel ±).

Sound and subtitles: `Player.GetProperties` lists the sound tracks (`audiostreams`,
`currentaudiostream`) and the subtitles (`subtitles`, `currentsubtitle`, `subtitleenabled`)
under the names of the yellow selection, and `Player.SetAudioStream` (`stream`: index) and
`Player.SetSubtitle` (`subtitle`: index or `"off"`) choose one as that selection does, remembered
for the channel. A track with `"http": true` comes without timeshift, teletext, subtitles and
HbbTV. The lists are empty while TVF is in the background and while a video of an HbbTV app has
the TV picture off.

Volume: `Application.SetVolume` (0 to 100, `"increment"` or `"decrement"`), `Application.SetMute`
(`true`, `false` or `"toggle"`) and the actions `volumeup`, `volumedown` and `mute` turn that of the
device, where TVF can. `TVF.GetState` then has `"volume": {"level": 20, "muted": false}`, and these
three are in its `actions`. On webOS they do nothing, and the volume is always 100.

`TVF.GetState` is not one of Kodi's calls. It tells a remote what its keys do while teletext or an
HbbTV app is on the screen. Without them `teletext` is `false` and `hbbtv` is `null`:

    {"actions": ["teletext"],
     "teletext": {"page": "100",
                  "keys": {"red": {"page": "101", "label": "Index"}, "green": {"page": "300", "label": "Programme"},
                           "yellow": {"page": "110"}, "blue": {"action": "close"}}},
     "hbbtv": {"url": "http://…/index.html", "title": "…", "keys": ["red"],
               "tvf": ["green", "yellow", "blue", "navigation", "numeric", "info", "vcr"],
               "colors": ["red", "green", "blue"],
               "labels": {"red": "Back to TV", "green": "Start"}}}

Open teletext takes all keys, also from an HbbTV app behind it. `page` is the page on the screen. A
colour key leads to the `page` that the broadcaster has set for it (FLOF or TOP); `label` is its text in the
last row, left out if that row does not belong to the keys or has the colour of the key more than once. Without
such a page the key does what `action` says: `prev` and `next` go to the page before and after, `index`
to page 100, and `close` leaves teletext. `actions` are actions of `Input.ExecuteAction` that not every
version of TVF or every device has: `teletext` opens teletext and closes it again, also over an HbbTV app that has the blue key.

`url` is the address of the page without its query, `title` the name of the app in the AIT (left
out if it has none). A key of a group in `keys` goes to the page if it is pressed now, and TVF
itself acts on those in `tvf`; one that is in neither does nothing. `colors` are the colour keys that
the page takes from the actions `hbbtv.red`, `hbbtv.green`, `hbbtv.yellow` and `hbbtv.blue` of
`Input.ExecuteAction`. These never act on TVF, and they reach the page before Red has given it the
keys, too; afterwards the app is open as with Red. `labels` is what the page writes next to them.
HbbTV has no such labels: `res/hbbtv/labels.js` reads them from the visible page, without rules for single
broadcasters, and leaves out what it is not sure of. A label that the page shows as a picture cannot be read.
TVF looks at the page about once a second, and only while a remote keeps asking (10 s after the last
call it stops), so they are missing in the first answer. A remote can ask every few seconds: the call is
not logged and does not bring TVF to the front.

`TVF.GetSettings` and `TVF.SetSettings` are for a settings page on the remote. The first returns the
choices of TVF's own page, so that a new one appears there by itself:

    {"language": "de", "restart": false,
     "sections": [{"name": "Allgemein",
                   "settings": [{"key": "keys.layout", "name": "Tastenbelegung", "value": "classic", "live": false,
                                 "options": [{"value": "classic", "name": "Standard"},
                                             {"value": "hbbtv", "name": "HbbTV zuerst"}]}]}]}

The names are in the language that the parameter `language` asks for (`"de"`, `"en"`), or in that of TVF if there
is no such translation; `language` in the reply says which. A `value` that somebody has written into the
preferences file may be missing in `options`. What has to be typed is not there: addresses, ports and logins, with
which TVF could lose its server or the remote. The fixed proxy is only offered while it is in use.

`TVF.SetSettings` takes `{"values": {"keys.layout": "hbbtv"}, "restart": true}`. It stores all values, or none
if one of them is wrong (error -32602, also while the settings are open on the TV). Settings with
`"live": true` take effect at once, the others when TVF starts the next time. The reply tells about
that: `{"restart": "no"}` nothing waits for it, `"due"` something does, `"now"` TVF starts again half a second later.
It only does so with `"restart": true`, and never in the background, where it would come to the front. Until then
`restart` in `TVF.GetSettings` is `true`, and a call without `values` can restart TVF later.

Home Assistant uses the same interface (Kodi integration, or plain JSON-RPC over
HTTP): `Player.Open` with `{"item":{"channelid":<channel number>}}` switches
channels and brings TVF to the front, `Player.Stop`, `Input.*` and the other calls
above work as for Kore.

## Languages

The user interface is multilingual. Source texts are English (written in the code
as `_("English text")`); translations live in `res/lang/<language>.json`, a flat
JSON object `{"English text": "translation"}` (German: `res/lang/de.json`). The
language comes from the launch parameter `lang` (e.g. `"lang":"de"`, remembered;
`"auto"` = TV menu language), otherwise from the TV's menu language, with English
as the fallback. Only the part before `-` or `_` counts (`de-AT` → `de`). A missing
file or entry keeps the English text; the log shows the active language (`[i18n]`).

Adding a language:

1. Copy `res/lang/de.json` to e.g. `res/lang/fr.json` and translate the values.
   The keys stay English – they are the source texts the app looks up.
2. Keep the printf conversions (`%s`, `%d`, `%u`, `%ld`, `%02d` …) in the same
   order; date formats such as `"%s %02d/%02d"` are translated the same way.
3. Run `tools/i18n_check.py` (`--missing` lists the missing texts): it reports
   missing entries (stay English), stale entries (text no longer in the sources)
   and printf conversions that differ between text and translation (exit code 1).

`package.sh` packages every `res/lang/*.json`. Test with e.g.
`ares-launch -d <tv> com.lsd.tvf -p '{"lang":"fr"}'`. Every language
except English uses a decimal comma (`i18n_decimal()` in `src/core/i18n.c`).

## Testing without a remote

With `"debug":5556` the app accepts commands via UDP. The port has no
authentication and is only opened with this launch parameter - use it for testing
in a trusted network only.

    echo "KEY GREEN" | socat - UDP:<tv>:5556          # key (names as in key_name)
    socat -u TCP-LISTEN:5558 OPEN:shot.png,creat &             # receiver
    echo "SHOT <pc>:5558" | socat - UDP:<tv>:5556   # UI as PNG (without video)
    echo "WHEEL 1" | socat - UDP:<tv>:5556                  # wheel
    echo "WEBJS document.title" | socat - UDP:<tv>:5556     # evaluate an expression in the HbbTV page; result as "WEBJS ..." log lines
    echo "AOFF clear 208" | socat - UDP:<tv>:5556           # sound offset of a channel: ms, or clear (also the last one set)
    echo "VDROP 20" | socat - UDP:<tv>:5556                 # test: discard 20 s of video (picture watchdog)
    echo "CUT 2" | socat - UDP:<tv>:5556                    # test: cut the recording's connection, fail 2 reconnects (5 = give up)
    echo "TVON" | socat - UDP:<tv>:5556                     # test: as if the TV was just switched on (Kore rule)
    echo "RECFILE http://<pc>:8000/file.ts" | socat - UDP:<tv>:5556  # test: play a TS file like a recording (the server must answer byte ranges)
    echo "LOCAL ttx/subtitles?page=777&since=0" | socat - UDP:<tv>:5556  # own teletext/subtitle memory (HTSP) -> log, with picture PTS
    echo "KEYSHORT YELLOW" | socat - UDP:<tv>:5556          # colour key or OK, short/long as if pressed (KEYLONG ...)
    echo "CHANNEL 208" | socat - UDP:<tv>:5556              # tune a channel by its number (instead of digits)
    echo "SERVICE <uuid> SWR3" | socat - UDP:<tv>:5556      # play a service of tvh without a channel (as the service list does; name optional)
    echo 'AIT {"name":"Channel","ids":[1,1007,4911],"apps":[{"org":1,"app":1,"control":1,"url":"http://..."}]}' | socat - UDP:<tv>:5556
                                                          # start the HbbTV app of a channel without tuning it
    echo "KEYLAYOUT hbbtv" | socat - UDP:<tv>:5556          # key layout of this run (classic: Standard); not stored
    echo "TRAFFIC 1" | socat - UDP:<tv>:5556                # test: a traffic announcement of the channel on (TRAFFIC 0: off) - its volume steps
    echo "SIZE 130 2" | socat - UDP:<tv>:5556              # the lists at 130 %, the time grid with 2 hours; not stored
    echo "SKIN glass" | socat - UDP:<tv>:5556               # a skin for all screens (SKIN banner glass: for a group; SKIN reload: read the files again); not stored
    echo "FRAMES" | socat - UDP:<tv>:5556                   # log what drawing the UI took since the last FRAMES (count, sum, longest pass)
    echo "PTR UP 300 480" | socat - UDP:<tv>:5556          # pointer: MOVE/DOWN/UP x y
    echo "CURSOR 0" | socat - UDP:<tv>:5556                # hide (1: show) the pointer on the screen
    echo 'LUNA luna://com.webos.settingsservice/getSystemSettings {"keys":["localeInfo"]}' \
        | socat - UDP:<tv>:5556                            # system service, reply in the log

HbbTV in its own renderer needs no HbbTV gateway: TVF injects the OIPF replacement
(`res/hbbtv/polyfill.js`) itself, and TVF's local proxy
serves dash.js for its A/V objects (`res/hbbtv/dash.all.min.js`, BSD,
`LICENSE-dashjs.txt`) at `http://127.0.0.1:8199/f/hbbtv-dash.js`. As before, WebKit
blocks http scripts on https pages (mixed content). The first and the last line of that file are ours:
they wrap dash.js in a function and keep it as `window.__tvfDash`, so that it neither replaces nor
picks up a `dashjs`, `define` or `module` of the page. A new version of dash.js needs both lines again.

`polyfill.js` keeps dash.js further behind the live point if a live manifest lists its
segments one by one and is renewed less often than the delay it suggests. Otherwise the
player reaches the end of the list and stands still until the next manifest arrives.

`polyfill.js` also makes `SourceBuffer.remove()` start a microsecond earlier. In live streams that
count their time from 1970, WebKit otherwise often leaves the first frame of a buffered range behind,
because the page can only pass the start as a rounded number. A player that then jumps back in front
of this frame finds video in the buffer and may not load any more.

`polyfill.js` gives an MP4 track with the number 0 a free number before the page's data reaches
`SourceBuffer.appendBuffer()`. MP4 does not allow the 0, but some players that build their MP4 in the
page use it. GStreamer (`qtdemux`) drops the media data of such a track, so the buffer stays empty.

`polyfill.js` reports the duration `Infinity` for a live stream whose manifest a page gives to a `<video>`
element directly. WebKit's own value is 0 there, because the manifest itself has a length, and after a
pause it is the time of that pause. While the stream plays, WebKit's duration follows the position, so
that its `ended` is true all the time; for these streams `polyfill.js` sets `ended` from the `ended` event
instead. Since the browser of TVF 1.1 WebKit itself reports `Infinity` there, and these replacements do nothing.
`seekable` still ends at the last position played and does not show the time-shift window
(TS 102 796, 9.4.2).

For the pages the relay is an HTTP proxy. It asks the servers to keep the connection open, as a
browser does, and finds the end of an answer itself (length, chunks). There are servers that cut
their files short after a request with `Connection: close`.

The same relay (`src/net/relay.c`) fetches media and licences for LG's own player, which
cannot use a proxy (`/r/<key>/...`, `/l/<key>/...`). The key is different after every start
and only valid for one server, and only TVF hands out such addresses. The relay refuses such a request
if the key is wrong or if it comes in through the proxy. A page therefore cannot use the relay to read
other web sites or to reach TVF's Kodi interface. `tools/relaytest.c` checks this on a PC.

Some DASH recordings of live channels keep the clock of the live stream in their segments, but their
manifest does not name the difference (`presentationTimeOffset`, 0 if it is missing). LG's player then
loads one segment of each kind and shows nothing, although it reports `playing`; the missing `audioInfo`
gives it away. For recordings with numbered segments the relay reads the time from the first segment. If it
is later than the length of a segment, it contradicts the manifest, and the relay adds the offset
(`src/net/mpdtime.c`, `tools/mpdtimetest.c`). Videos that LG's player loads without the relay, because no
proxy is set for the channel, stay as they are.

There are two players for the videos of a page: WebKit itself, or LG's own player (`media.js`,
`src/app/hbbmedia.c`). TVF decides before each app (`choose_player()` in `src/app/hbbweb.c`). It takes
WebKit if WebKit can play the protected videos as well: the bundle has `media` and `eme` in `features`,
and the TV has a Widevine library that fits (see EME below). Otherwise LG's own player plays the videos.
Whether a library opens only shows when a page plays its first protected video. If it does not open then,
TVF treats it as missing until the next start, and the next app gets LG's player. The setting *Videos*
(`web.media`, or `WEBMEDIA auto|browser|tv` from outside) chooses one of the two for good. With *Browser*
on a TV without such a library, protected videos only play in pages that hand their license address to
the DRM agent, but not in ORF ON.

Media in WebKit (bundle with `media` in `features`, wpe-webos media build): WebKit plays
`<video>`/MSE itself; its sinks send the streams to the
media server `src/app/webmedia.c` (protocol: wpe-webos `PROTOCOL-MEDIA.md`), which
feeds them into the decoder; `media.js` then only runs in selective mode (A/V objects,
and the page's own `<video>` elements with DASH, in both cases only after a PlayReady
initiator to the OIPF DRM agent, keep playing via LG's pipeline, `hbbmedia.c`). The picture size for the exported video window then comes
from that pipeline's VIDEO_INFO, not from the last live picture. webOS 4 needs more: every pipeline has its own
window there, and the video plane stays closed until TVF has passed VIDEO_INFO on (`smp_api_video_info`,
`smp_api_set_rect`). The decoder can only start at
a keyframe: for a seek to a picture between two of them it gets the keyframe before it and decodes up
to that picture without showing anything (`ptsToDecode`). What it has taken but not shown yet stays in
memory, so that a page can replace the buffered video alone (another quality) without losing sound.
While a page is paused, WebKit hands out no data, not even after a seek; the old picture then stays on
the screen until the page plays again. A/V objects offer the speeds 0.5, 1, 1.5, 2 and 4 if the TV's
media library has `SetPlayRate`; for any other value the page gets the closest one (`polyfill.js`). An
app that is not visible does not get the decoder; the live picture keeps it. The TV has two decoders. A
third pipeline makes it send error 600 to the oldest one, and `Load()` of the new one waits until that is
unloaded, for 20 s at most (then error 601). A video that the page has paused therefore gives up its pipeline
and gets a new one when it plays again. `WEBMEDIACT LIVE|none` sets
the `contentsType` of these pipelines. Test bench without a TV: `tools/webmedia-test`
(media server with an emulated decoder, run against WebKit under qemu); `player_test.py` in the same
directory needs no WebKit. It checks that every pipeline gets its picture and its window, that one which
never starts to play is replaced, and that a paused video gives its decoder to another one.

EME (bundle with `eme` in `features`): TVF is the CDM host for WebKit
(`src/app/cdm.cpp`, `webdrm.c`; counterpart: libocdm in wpe-webos). The TV's CDMs
are Chromium library CDMs (interface in `third_party/cdm`). Widevine
(`/usr/lib/libwidevine-wrapper.so`, via `com.webos.service.widevine`) works from
within the app; `Decrypt()` returns the sample for the secure video path (header
`ibpi` in front of the unmodified data), which goes into the BUFFERSTREAM pipeline
together with `option.drm.type` and `svpVersion`. TVF only announces EME to the pages if the TV has a
Widevine library that fits. webOS 4 has an older one, which LG's own browser uses,
`/usr/lib/libwvcdm_shared.so`. `cdm.cpp` hosts it as well: it puts version 8 of the interface behind the
newer one, and `svpVersion` is 30 instead of 40. This library has a secure path for the picture only. As
in LG's browser, TVF therefore gets the sound back ready to play (`is_video` is 0) and passes it on to
the decoder. If it asked for the sound with the metadata of the secure path, the TV's pipeline would
recognize none, and the video would not go on after a pause. Whether a TV has recognized the sound of a
page's video shows in the log line `[webmedia] ... AUDIO_INFO`. PlayReady (`libplayreadycdm.so`) does not run in the
app process: the porting kit needs the secure partition and
root-only devices (`/dev/lg/crypto0`); TVF therefore does not offer it for EME
(`TVF_CDM_PLAYREADY=1` for experiments), and PlayReady stays with the OIPF DRM agent and
LG's DRM service. Pages that choose the DRM system based on the device get Widevine
(`res/hbbtv/drm.js`): the capability list carries the Widevine DRMSystemID on all
video profiles, also on the HEVC profiles of a UHD panel (ORF counts a profile without a
DRMSystemID as PlayReady-capable), and Joyn gets its switch `__dev-drm-widevine` (otherwise LG → PlayReady).

Without EME, protected videos play through LG's own player: the page hands its
license address to the OIPF DRM agent, and the TV's PlayReady client fetches the license through the relay
(`src/app/hbbdrm.c`, `res/hbbtv/drm.js`). Where the browser itself has PlayReady (never on webOS),
`drm.js` gives that address to EME instead, and no native player takes part. Two things are needed for ORF ON. A list on ORF's server names the
devices that may play protected videos in each of the app's two players, and it rules out the HbbTV player for
LG TVs that report HbbTV/1.5 or newer, as TVF does; `drm.js` allows it. And the PlayReady client of webOS 4
leaves `&amp;` in the license address, which the relay turns back into `&`. ORF's live section stays closed
in this player, because ORF allows it for no device at all.

Testing EME without WebKit:

    echo 'CDMTEST com.widevine.alpha https://cwip-shaka-proxy.appspot.com/no_auth <PSSH base64>' \
        | socat - UDP:<tv>:5556     # session, license, keys, Decrypt -> log [cdmtest]

Diagnostics: with `cmake -DTVF_DRM_DEBUG=ON` TVF exports `PmLogGetContext`/`_PmLogMsgKV`
and `open` (`src/app/drmdebug.c`) - the DRM modules' messages and
failed accesses to `/dev/...` then show up in the log. Test bench:
`tools/webmedia-test` has an emulated CDM (`fake_cdm.c`), counterpart:
wpe-webos `sdk/tests/eme`.

The UI can also be rendered on a PC (LVGL into a buffer, PNG):
`tools/uitest` (usage in the header of `tools/uitest/build.sh`; the test data is fetched
read-only by `mkgrid.py`/`mkrecs.py` from a running TVF's Kodi JSON-RPC, `TVF_KODI=<tv>:8080`).

## Structure

| Path | Contents |
|---|---|
| `src/app` | `main.c` (event loop, keys, pointer, wheel, foreground/background, settings defaults), `tvsrc.c` (channels, EPG, live via HTSP), `tvrec.c` (recordings/timers/positions via HTSP), `recplay.c` (recording playback), `recindex.c` (time→byte from PCR samples), `tshift.c` (timeshift), `sidedata.c` (teletext/subtitle/AIT memory of the HTSP subscription), `pmtinfo.c` (teletext subtitle pages from the PMT), `tvhstat.c` (reception info from the live subscription), `reception.c` (that info in the banner and the information window), `ta.c`/`taswitch.c` (when to switch for a traffic announcement; doing it), `kodi.c` (Kodi JSON-RPC for Kore and Home Assistant, with `src/net/mdns.c`), `luna.c` (system services via libhelpers), `keys_sdl.c`, `debugctl.c` (test commands); HbbTV: `webr.c` (WebKit renderer process), `hbbweb.c` (HbbTV session, keys), `hbbtv.c` (entry rewrites, `res/hbbtv/entry.json`), `egress.c` (proxy rules), `hbbmedia.c` (media via media.js), `hbbdrm.c` (OIPF DRM agent), `webmedia.c` (media server for WebKit's own playback), `webdrm.c`/`cdm.cpp` (EME: CDM host for the TV's DRM modules), `cdmtest.c`, `drmdebug.c` (build option) |
| `src/player` | TS demuxer, Starfish binding (`smp_api.cpp`, ACB on webOS 4), HTSP and HTTP feeders, HLS, MP2→PCM |
| `src/net` | HTSP (`htsp.c`: one connection, subscription routing; `htsmsg.c`), HTTP client (Digest, chunked, Range, TLS, proxy), `fetch.c` (asynchronous GETs and POSTs of forms), `tvhapi.c` (tvheadend's HTTP API), `tvhconf.c` (what the tuners receive), `muxhold.c` (holds a tuner on a transponder), `relay.c` (local proxy for WebKit), `mpdtime.c` (DASH manifests without a start time), `mdns.c`, MD5, SHA-1 |
| `src/core` | Log, `platform.h` (what the system has that TVF is built for: the values of webOS, which other systems change), `prefs.c` (settings file), `i18n.c` (UI translations), `ttxdec.c`/`dvbsubdec.c` (teletext and DVB subtitle decoders) |
| `src/ui` | `ui.c` (fonts, images, building blocks), `ui_sdl.c` (display), `osd.c`, `info.c`, `epg.c`, `choice.c`, `recdlg.c`, `recbrowser.c`, `settings.c`, `osk.c` (on-screen keyboard), `search.c`, `server.c`/`setup.c`/`spectrum.c`/`dish.c` (reception and scan), `ttx.c`, `subs.c`, `imgtrim.c`, `keys.c`, `lv_conf.h` |
| `third_party` | LVGL (submodule), cJSON, minimp3, stb, Chromium CDM headers |
| `res/fonts` | Lato (OFL), Bedstead (CC0, teletext) |
| `res/skins` | the skins: look and layout of the screens as JSON, with their fonts (`src/ui/skin.c`, [SKINS.md](SKINS.md)) |
| `res/hbbtv` | OIPF replacement (`polyfill.js`), `media.js`, `drm.js`, dash.js, `entry.json`, `egress.json` (+ example) |
| `res/lang`, `res/langnames` | UI translations (`de.json`), see "Languages"; language names |
| `licenses`, `THIRD_PARTY_NOTICES.md` | third-party licences (also packed into the IPK) |
| `tools/tsprobe.c` | Check the TS part on a PC (file or URL) |
| `tools/rdstest.c` | Check the RDS part on a PC: label, TP/TA and slides of the RDS streams of a TS file |
| `tools/tatest.c` | Check when a traffic announcement switches the station and back (`src/app/ta.c`) |
| `tools/relaytest.c` | Check on a PC what the relay hands out, to whom, and where an answer ends (`src/net/relay.c`) |
| `tools/labelstest.html` | Check in a browser which labels of colour keys `res/hbbtv/labels.js` finds in a page, and whether it knows of what there is something to see (serve the repository over HTTP) |
| `tools/ttxtest.c` | Check on a PC what the coloured keys of teletext are called (`src/core/ttxdec.c`) |
| `tools/koditest.c` | Check on a PC the sound tracks, the subtitles and `TVF.GetState` over the Kodi interface (`src/app/kodi.c`) |
| `tools/mpdtimetest.c` | Check on a PC which DASH manifests get a start time (`src/net/mpdtime.c`) |
| `tools/cdmtest.cpp` | Check on a PC how the CDM host works with a Widevine library like the one of webOS 4 (`src/app/cdm.cpp`) |
| `tools/uitest` | Render the UI on a PC (PNG), without SDL/TV |
| `tools/webmedia-test` | Test bench for the WebKit media server and CDM host |
| `tools/tsmuxtest.c` | Pack a TS file anew with `src/player/tsmux.c` (to check with ffmpeg) |
| `tools/i18n_check.py` | Check the translation files against the sources |

The SDL surface lies above the video layer; LVGL draws in ARGB8888, and whatever is
not drawn stays transparent (the window surface requests 8-bit alpha for this).
On webOS 5+ the video layer is attached to an exported SDL window (webOS 25
no longer has ACB). webOS 4 has no exported windows: there ACB
(`libAcbAPI`, via `dlopen`) binds each pipeline to the video layer — mediaId and LOADED
after `Load()`, then PLAYING, the video data from VIDEO_INFO via
`setMediaVideoData`. The app decides at startup which route to use, based on whether
the TV's SDL has `SDL_webOSCreateExportedWindow`.

## Pitfalls

* Never load H.264 with `adaptiveStreaming` 3840x2160@60: error 601 on webOS 25.
* Look up optional functions (exported windows, newer Starfish methods) with `dlsym`,
  never via weak symbols: in the executable (no PIE) their
  address is the PLT entry, never NULL — if the function is missing, the call jumps to 0.
* webOS 4: `AcbAPI_setMediaVideoData` writes a task number (third
  parameter `long *`), unlike the SDK header says — without it, a crash in `createTask`.
* webOS 4: `Play()` already arrives from LOADCOMPLETED, while `Load()` is still running.
  ACB only accepts PLAYING after mediaId+LOADED (otherwise the audio is only released after
  ~7 s) — `smp_api` holds it back until then.
* webOS 4: without `AcbAPI_setMediaVideoData` a pipeline plays, reports its pictures and has sound, but the
  screen stays black, and nothing in the log says so. Look at the screen, or take a picture of it that
  includes the video (`/tmp/screen.jpg` on the TV):
  `LUNA luna://com.webos.service.tv.capture/executeOneShot {"path":"/tmp/screen.jpg","method":"DISPLAY","width":960,"height":540,"format":"JPEG"}`
* webOS 4: a pipeline can stay on its first picture for good although it is told to play and has all the
  data it needs (seen once in about 120 starts of a UHD video, cause unknown). Normally `PLAYING` follows
  the first picture within 80 ms. `webmedia.c` therefore loads the pipeline again if it has not come after
  1.5 s, twice at most: `the TV does not start to play - loading again`.
* webOS 4: the system only hides the Magic Remote pointer if the app sets an
  idle time (`SDL_HINT_WEBOS_CURSOR_SLEEP_TIME`, 5 s here) — otherwise it stays
  on screen, and a CURSOR_HIDE never arrives.
* Crash: the app writes the signal, pc/lr including the library, and a backtrace to the log;
  resolve addresses in `tvf` with `addr2line` from the SDK.
* Wi-Fi: with a poor connection a webOS 4 TV only got ~3 Mbit/s
  (ORF1 HD needs ~10) — stuttering and slow start; reconnecting helped
  (13–18 Mbit/s). Checking without the app: `curl` in the TV's developer mode.
* `ares-launch` does not restart a running app — use `--close` first.
* HTSP stream: teletext and subtitles come from the subscription (tvh sends the
  TELETEXT and DVBSUB streams without a patch). The page memory starts with the
  subscription – right after a channel change a page is there once it was broadcast
  (page 100 within seconds, rare pages after a full cycle). It is kept for timeshift jumps
  and reconnects of the same channel; subtitle events are dropped then (new time base,
  `epoch` in the replies). Teletext subtitle pages (777, 150) are listed once one was
  broadcast; a remembered choice starts then. tvh stamps teletext with the PCR instead of
  the PES PTS – measured on ORF1 the PTS is only ~60 ms later, so subtitles are not early
  noticeably. A plain tvh's HTSP does not carry the DVB subtitling type; TVF reads it from the PMT
  (see above) for the "hard of hearing" label.
* tvh timeshift option "Include teletext" (Configuration → Recording → Timeshift, expert)
  works the wrong way round (tvh commit 349fa78cb, 2017): when it is ON, teletext packets
  are *not* written to the timeshift buffer – after a jump back there is no teletext and
  no teletext subtitles until live again (DVB subtitles are not affected). Leave it OFF.
* TVF uses only HTSP and tvh's HTTP server (PMT via `/stream/channelid?profile=pass`,
  `imagecache`, `/dvrfile`). A plain tvheadend (checked with upstream 941d132fd, HTSP 44) works; a tvh with
  the HTSP extensions (component tag, subtitling type, teletext pages, receiver mix) saves the
  PMT lookup, and one with an instant-zap buffer (keyframe from a ring buffer, warm muxes)
  speeds up the HTSP start without any setting in TVF.
* Lato has no arrow/check-mark symbols: use Montserrat (LV_SYMBOL_*) for them in separate
  labels, otherwise tiny_ttf searches for each character in vain and logs errors.

Logo: `logo.svg` (the font Lato Black must be installed), icons generated from it:
`rsvg-convert -w 80 -h 80 logo.svg -o icon.png` and
`rsvg-convert -w 130 -h 130 logo.svg -o largeIcon.png`.
