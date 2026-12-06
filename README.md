# Nucleo

*[Italiano](README.it.md) · [The Nucleo Standard](docs/STANDARD.md) · License: GPL-3.0 with an additional permission for Espressif's libraries ([LICENSING.md](LICENSING.md))*

Nucleo is an operating system with a fluid touch interface for ESP32-S3 boards with a small display. It runs at 60 frames per second locked to the panel's refresh, with no tearing. The [Nucleo Standard](docs/STANDARD.md) defines what "fluid" means, how it is measured, and the UI/UX components every screen uses.

This repository also contains a QEMU emulator of the reference board, the Waveshare ESP32-S3-Touch-LCD-1.47 (and the 1.47B). It runs Nucleo, or any ESP-IDF firmware for that board, unmodified, with the display, touch, audio, microSD and network modelled.

<p align="center"><img src="docs/media/nucleo-hero.gif" width="260" alt="Nucleo: lock screen with the passcode, home screen, 3D app"></p>

<p align="center"><b><a href="docs/media/nucleo-demo.mp4">Watch the full tour (1:44, with sound)</a></b>: lock screen, home, 3D, Music, Video, Photos, Spotify, Files, Sync.</p>

Every frame of the video and the screenshots comes from the emulated panel in exact virtual time at 240 MHz, one frame per panel refresh (60 per second), at full brightness, and no frame is retouched. During the recorded tour no frame went over its 16.7 ms budget and none was lost. Spotify runs against a local simulator of its Web API, and the covers are NASA images.

## Screenshots

![Nucleo screens: lock screen, passcode, home, 3D points, 3D solid, music player, photos, Spotify player, Spotify playlists, files, settings, Sync](docs/media/screens.png)

<p align="center">
<img src="docs/media/screen-video.png" width="400" alt="Video player in landscape with its overlay">
<img src="docs/media/screen-spotify-devices.png" width="172" alt="Spotify: choosing the device that plays">
<img src="docs/media/screen-music-library.png" width="172" alt="Music library with the mini player">
</p>

The Sync web app, served by the board:

![Sync web app: music library](docs/media/web-music.png)

<p align="center">
<img src="docs/media/web-photos.png" width="400" alt="Sync web app: photos">
<img src="docs/media/web-spotify.png" width="400" alt="Sync web app: Spotify login">
</p>

## What's in Nucleo

- **Shell:** home screen with dot-matrix clock, control center, app windows that zoom from their tiles, spring physics everywhere, lock screen with a 4-digit passcode.
- **Graphics:** a display list redrawn only where it changed. Both cores rasterize strips that go to the panel over DMA, timed by the panel's scan (no TE pin needed). Fills, blends and shading run on the ESP32-S3 vector unit (PIE).
- **Priority queues:** like iOS's main thread. The UI task does nothing but UI; audio, input, rendering, decoding and networking each have their own priority.
- **Apps:**
  - 3D (point cloud, solid, waves), Water, Piano, Glyph, Timer, System, Settings;
  - Music (MP3), Video (MJPEG with AAC or MP3 audio, landscape);
  - Photos, Files (microSD explorer);
  - Spotify (official Web API remote: now playing, controls, volume, devices, playlists).
- **Sync** (Settings › Sync): a web app served by the board for putting music, videos and photos on it, browsing the card and saving the home Wi-Fi. It converts everything in the browser before upload: MP3 at 128 kbit/s, MJPEG 320×176 at 30 fps, JPEG at screen size.

## Quick start (macOS, Apple Silicon)

```bash
tools/setup.sh                 # build environment, ffmpeg, Espressif QEMU + this repo's patch (no sudo)
                               # ESP-IDF v5.5 must be installed separately (~/esp/esp-idf or $IDF_PATH)
. tools/idfenv.sh && idf.py -C os build
tools/mkmedia.sh image         # microSD image with the sample music, videos and photos (media/sd)
./esp32s3-lcd147 -b touch --sd run/media.img os/build
```

- **The emulator window:**
  - the mouse is your finger;
  - B or Space is the BOOT button, which locks the screen;
  - the sound comes from the Mac.
- **Sync:** open Settings › Sync, then http://127.0.0.1:8080 on the Mac. QEMU has no Wi-Fi radio, so the emulator uses an emulated Ethernet adapter and forwards that port.

For the real board, build with Wi-Fi and flash:

```bash
idf.py -C os -B os/build-board -D SDKCONFIG=$PWD/os/build-board/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.board" -p PORT flash
```

## Measuring fluidity

```bash
tools/bench.sh --mhz 240       # scripted benchmark, exact virtual time: per-scene frame table and torn refreshes
tools/bench.sh --mhz 125       # same with the pessimistic CPU profile
tools/bench-board.sh PORT      # the same benchmark on the real board, plus measured PSRAM/flash speed
```

**Latest emulator results**, over more than fifty scenes:

- **240 MHz:** 0 frames over budget, 0 lost, 0 torn refreshes.
- **125 MHz:** 0 lost frames during playback, scrolling and animation; a few lost only in full-screen transitions.

The emulator is optimistic about memory: PSRAM, flash and cache misses cost nothing, and every instruction takes one cycle. The real board is the reference (see [§3 of the Standard](docs/STANDARD.md#3-how-fluidity-is-measured)). Results from real boards are welcome.

## Video and screenshots

```bash
tools/demo-video.sh            # builds the demo firmware, records the scripted tour, writes docs/media/
tools/web-screens.sh           # screenshots of the Sync web app (headless Chrome on the device simulator)
```

The demo build (`-D NUCLEO_DEMO=1`) follows a fixed script in `os/main/autopilot.c`, starting from the lock screen. The emulator records it with `ESP32S3_PANEL_DUMP=FILE`: every panel refresh is appended to FILE as raw RGB24 172×320, so in exact virtual time the file is a true 60 fps video. Pixels are recorded at full brightness, as in a screenshot (add `ESP32S3_PANEL_DUMP_BACKLIGHT=1` to apply the backlight level too). The board's audio comes from `--wav`.

## Status and known limits

- **Wi-Fi on the real board:** the code (own access point, or the home network saved from the web app) compiles, but it has not been run on hardware yet. Free internal RAM with the radio on is tight (85 KB of static DRAM left).
- **Bluetooth audio:** not possible. The ESP32-S3 has no Bluetooth Classic (A2DP) and no LE Audio. The Spotify app sends playback to another device instead.
- **Nucleo as a Spotify speaker (cspot):** paused. Since late 2025 Spotify refuses audio keys to unofficial receivers for most accounts.

## Repository layout

```
os/                Nucleo (ESP-IDF project): main/ sources, web/ the Sync web app, assets/ fonts
docs/              the Nucleo Standard (English and Italian); media/ video and screenshots
esp32s3-lcd147     emulator launcher
esp32s3-lcd147-qemu.patch   all QEMU changes (board models, panel scan, I2S, buzzer, audio fixes)
tools/             setup, benchmarks, guided tours, media preparation, mocks for the web app and Spotify
media/sd/          sample microSD content (public domain / CC0, see media/sd/CREDITS.txt)
```

The detailed emulator documentation (what is modelled, timing, limits) is in the [Italian README](README.it.md).

## License

- **Nucleo** (the `os/` firmware, the web app and the tools) is licensed under the **GNU GPL version 3**, with an additional permission to link with the ESP-IDF framework and Espressif's binary libraries ([LICENSING.md](LICENSING.md)).
- **The QEMU patch** is GPL-2.0-or-later, like QEMU.
- **Third-party parts keep their licenses:**
  - Space Grotesk: OFL-1.1;
  - lamejs: LGPL-3.0, served unmodified as a separate file;
  - Espressif components (esp_audio_codec, esp_new_jpeg), downloaded by the ESP-IDF component manager: Espressif's licenses;
  - sample media: public domain or CC0 (also what the video and screenshots in `docs/media` show; see `media/sd/CREDITS.txt`).
