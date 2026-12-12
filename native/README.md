# Couchtunes native (proof of concept)

A second app, next to the web version, written in C++ with SDL2 so it draws straight to the screen with no browser in between.
It installs separately (`com.cadence.navidrome.native`).

**Status:** experiment. Album grid, album page, playback (the server converts to MP3), remote and magic remote.

## Settings (no login screen yet)

Create a file on the TV with your server details, for example over SSH:

```
/home/root/couchtunes-native.json
{"server": "https://music.example.com", "user": "name", "password": "secret"}
```

Add `"insecure": true` only if your server has a self-signed certificate.

## Build

Desktop (for development): `make`, then `build/couchtunes-native` (needs SDL2, SDL2_ttf, SDL2_image, SDL2_mixer, libcurl, OpenSSL dev packages).
webOS: built in CI (`.github/workflows/native.yml`) with the webosbrew native toolchain.

`--config file`, `--shot out.png --script "R,OK,D,OK"` render a frame offscreen for checking the layout without a TV.

The bundled font is DejaVu Sans (Bitstream Vera licence, see `assets/DejaVu-LICENSE.txt`).
