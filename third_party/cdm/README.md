# Chromium CDM API (webOS variant)

`content_decryption_module.h` and `content_decryption_module_export.h` are the
Chromium "library CDM" interface (BSD-3-Clause, The Chromium Authors) in the
form used by Kodi's inputstream.adaptive
(https://github.com/xbmc/inputstream.adaptive, `lib/cdm/cdm/media/cdm/api`),
which carries the webOS changes under `TARGET_WEBOS`:

- module entry point `InitializeCdmModule_10`,
- `ContentDecryptionModule_10/_11::Decrypt()` takes a third argument, the
  stream type.

The TV's CDMs implement this interface: `/usr/lib/libwidevine-wrapper.so`
(Widevine, talks to `com.webos.service.widevine`; `Decrypt()` returns the
sample with secure-video-path metadata appended) and
`/usr/lib/libplayreadycdm.so` (PlayReady). TVF's `src/app/cdm.cpp` is the host.

`content_decryption_module_8.h` is version 8 of the interface, as in Chromium 53
(same licence), reduced to what differs from the newer one. The Widevine library
of webOS 4, `/usr/lib/libwvcdm_shared.so`, implements it with two changes by LG.
They were read from the library of webOS 4.4; the header that LG published for
its Chromium 53 does not have them:

- the function table has two entries more, one behind `Decrypt()` and one behind
  `OnQueryOutputProtectionStatus()`,
- `InputBuffer` has three more fields, which the library does not read.

`InputBuffer` ends with `is_video`, as in the published header. TVF always sets it,
for sound as well: the library then returns the sample as it came, with metadata for
the secure video path in front of it. The TV's pipeline recognizes no sound in that, so
the pages only get this library for experiments (`cdm_supported()` in `cdm.cpp`).

`cdm.cpp` compares the table with the library's symbols before it calls anything
through it.
