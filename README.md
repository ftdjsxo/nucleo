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
  - `--real-size` opens the window at the real board's size (the display measures 1.47" diagonally on the Mac's screen, computed from the screen's physical size); the window can be resized, and View › Real Size (Cmd-0) snaps it back;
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

**Latest emulator results** (47 benchmark scenes):

- **240 MHz:** 0 frames over budget, 0 lost, 0 torn refreshes out of 7,102.
- **125 MHz:** 0 lost frames during playback, scrolling and animation; 7 lost in full-screen transitions (closing apps, opening Video, the lock screen appearing).

The emulator is optimistic about memory: PSRAM, flash and cache misses cost nothing, and every instruction takes one cycle. The real board is the reference (see [§3 of the Standard](docs/STANDARD.md#3-how-fluidity-is-measured)). Results from real boards are welcome.

## ESP32 + ILI9341 (light version)

Nucleo also runs on a classic **ESP32** (WROOM-32, 4 MB flash, no PSRAM) with a common **2.4"/2.8"/3.2" ILI9341 240 × 320 SPI module** (XPT2046 resistive touch, microSD slot). It has the same shell, springs and dot matrix, laid out for 240 × 320. Tested on an HW-394 DevKit (30 pins) with a LAFVIN 3.2" module (the lcdwiki MSP3218 board).

Without PSRAM the internal RAM is tight, so Nucleo runs it like a phone OS: one firmware, and whatever isn't working right now doesn't hold memory. The microSD doubles as encrypted **swap** (2 MB): apps in the background, caches and idle services go there and come back where they were, while the radio, the audio stream and the frames on screen stay in RAM. The UI stays at 60 fps (0 dropped frames in the exact-timing benchmark, music included).
- **Built in:** lock screen, 3D, Water, Piano, Music, Files, Glyph, Timer, System, Settings, Wi-Fi, the Spotify remote and the SSH Terminal.
- **Apps from the microSD** (`.par` files built with the Nucleo SDK in `os/sdk`): Photos, Text and Video ship with the firmware and are copied to `/sd/apps` at boot; Files opens `.par` files and the file types they declare. Video plays the MJPEG files Sync prepares at half resolution and 256 colours, without sound (about 15 fps on the board).
- **`/Library` on the microSD:** every app gets `/Library/<App>/` for its `<App>.state` (its preferences, like iOS user defaults: `key=value` lines) and the files it needs to run (caches, documents). The app chooses per file whether it is stored in the clear or encrypted (AES-128 with a per-device key kept in flash: it survives a reboot but can't be read off the card elsewhere). Secrets (tokens, passwords, keys) never go to the card: they stay in flash (`NFKeychain`). Without a card, preferences live in flash as before. SDK API: `NFLibrary*`, `NFDefaults*`, `NFKeychain*` in `NucleoFoundation.h`.
- **Claude** (`os/sdk/apps/Claude`, a `.par` app): chat with Claude through the Messages API, streamed. Sign-in uses an API key from your Claude Console account (platform.claude.com, billed there, separately from claude.ai plans): paste it from your phone on a page the device serves, or type it; it is checked with a free request and kept in flash (`NFKeychain`). With a card the conversation lives encrypted in `/Library/Claude` and survives reboots; each request body is streamed from there. The reply is parsed byte by byte as it arrives (thinking blocks and their signatures are sent back unchanged, as the API requires). Default model Claude Opus 5.5 (effort low), Sonnet 5.5 and Haiku 5.5 from the menu. `tools/claudesim.py` simulates the API for the emulator.
- **Apps written by Claude** (Claude > Menu > New app, with a card): describe an app and Claude writes it in **NucleoScript**, a small JavaScript subset that the firmware runs (`os/main/nscript.c`: a single-pass compiler to bytecode, a stack machine and a mark-and-sweep collector). The language, the drawing and system functions and the reply format are in the system prompt (`NFScriptGuide`). The device checks the code before installing it: it compiles it and runs a few frames without a screen, taps included. An error goes back to Claude with its line, and Claude fixes it (up to two rounds). The app becomes a real `.par` in `/sd/apps/Claude/<Name>.par`, with its name, its 7×7 icon and the `NFProcessScript` flag, and goes on the home screen if there is room. It runs in an app zone like any other (15 KB: the compiled program, its objects and the machine), goes to swap and comes back where it was. Its API covers immediate-mode drawing every frame (`draw`, `update(dt)`, `touch`) and buttons that return true when tapped, plus saving to its `/Library` folder, `fetch`, the keyboard, menus and alerts. Light mode applies to these apps too. Endless loops and too-deep code become errors, not freezes. `tools/nscript/run.sh` tests the interpreter on the Mac, `mem.sh` estimates a script's memory on the board and `mkpar.py` packs a `.js` file into a `.par`; `tools/claudesim.py --app-bug` also simulates a first version with an error.
- **Network for apps:** `NFHTTPRequest*` (HTTP/HTTPS, a task per request, the response delivered in pieces as it streams), `NFNetworkUse`, network events through a delegate (`didConnectToNetwork`, `isNegotiating`, `didLoseConnection`), `NFWebFormPresent` (a one-field page for the phone).
- **Light mode** (Settings > Light mode, kept in flash): the whole system turns light, home, control center, Settings, keyboard and SDK apps included; grays are inverted while real colors (accent, Spotify green) and images stay. An app can force its look in its entitlement: `appearance = APPEARANCE_DARK` for built-in apps (Spotify, Terminal, 3D, Water), `NFProcessDarkAppearance` / `NFProcessLightAppearance` in `NUCLEO_APP` for `.par` apps (Video).
- **Closing from the bottom edge:** when the app has controls down there or the keyboard is open, the first swipe only lights up the bar (the touch stays with the app) and a second swipe within 3 s closes, like iOS full-screen apps.
- **Spotify covers:** with a card, every image is downloaded in pieces to `/Library/Spotify/Caches` (an interrupted download resumes where it stopped), decoded from there and kept ready on the card, encrypted: when it scrolls back on screen it comes back in milliseconds, with no network, even after a reboot. RAM only holds what is on screen (the cover in four 8 KB bands that fit in fragmented memory, the thumbnails of the visible rows).
- **Left out:** Sync, which needs PSRAM, and a Bluetooth keyboard: Classic Bluetooth alone overflows the static RAM by 22 KB.

### Flashing it, step by step

1. **Tools (macOS):** ESP-IDF v5.5 in `~/esp/esp-idf` (or `$IDF_PATH`), then `tools/setup.sh` for the rest. A USB cable that carries data.
2. **Wiring:** with the board unplugged, connect the module as in the table below. `tools/esp32.sh pins` prints it too. Keep the wires short, under 10 cm.
3. **Orientation:** the board build assumes the display is mounted upside down, as on the test bench (`CONFIG_NUCLEO_LCD_ROTATE_180=y` in `os/sdkconfig.esp32.board`). If yours is the right way up, set it to `n`.
4. **Flash:** plug the ESP32 in and run:
   ```bash
   tools/esp32.sh flash                       # the first /dev/cu.usbserial-*
   tools/esp32.sh flash /dev/cu.usbserial-210 # or a given port
   ```
   It builds the firmware and writes the bootloader, the partition table and the app (0x20000). The NVS partition (saved Wi-Fi, passcode) is left alone.
   - It overwrites the board's firmware. To keep a copy, first run `. tools/idfenv.sh && python -m esptool --chip esp32 -p PORT read_flash 0 0x400000 backup.bin`; `tools/esp32.sh restore backup.bin` writes it back.
   - If writing fails with serial noise, slow it down: `ESPBAUD=115200 tools/esp32.sh flash`.
5. **Check it:** `tools/esp32.sh log` restarts the board and shows 20 s of console. You should see `ILI9341 240x320, SPI 80 MHz`, `T_IRQ (GPIO32) a riposo: alto` and, every second, a line with `fps 60`.

### First boot

- **Unlock:** swipe up on the lock screen. Settings › Passcode adds a 4-digit code.
- **Wi-Fi:** open Settings › Wi-Fi, pick the network and type the password on the on-screen keyboard. The network and its WPA2 key stay in the board's NVS.
- **Spotify:** open Spotify. The board shows an address; open it on a phone or computer on the same network and follow the page.
  - Create an app at developer.spotify.com/dashboard and add `http://127.0.0.1:8080/` as its Redirect URI.
  - Paste the Client ID, log in, then paste back the address you land on.
  - The board is a remote for the devices where Spotify plays. Playback commands need Spotify Premium, a rule of the Web API.
- **Terminal:** tap "+ New server" and fill in host, port and user.
  - The first time, the server's key fingerprint shows up. Compare it with the server's own (`ssh-keygen -lf /etc/ssh/ssh_host_ecdsa_key.pub`) and accept.
  - Log in with the password. With "Save key on server" on, the board installs its own key in `~/.ssh/authorized_keys`, and later logins need no password.
  - The server needs an ECDSA or RSA host key; OpenSSH has both by default.
- **Date and time:** Settings › Date & Time. The board has no clock battery: after a power cut the time starts again from the last one saved, every 10 minutes.
- **Standby:** a few seconds on the lock screen, or the BOOT button, turn the screen off and put the ESP32 in light sleep. A touch or BOOT wakes it.

### If something is off

- **White screen:** check SDO, CS and VCC. In the log, `0Ah` should read `9c…`.
- **Image dirty or shifted:** use shorter wires, or set Clock SPI to 40 in `idf.py -B os/build-esp32-board menuconfig` › Nucleo. Full-screen animations then run at about 30 fps.
- **Touch mirrored or rotated:** in the same menu, `NUCLEO_TP_INVERT_X`, `NUCLEO_TP_INVERT_Y` and `NUCLEO_TP_SWAP_XY`.
- **Wi-Fi doesn't connect:** WPA3-only networks aren't supported. Nucleo speaks WPA2; mixed WPA2/WPA3 routers are fine.
- **microSD not found** (`sd: nessuna scheda` in the log): the card is read at boot and whenever it's inserted. Check the four SD wires; on 30-pin DevKits GPIO16 is printed **RX2**. With jumper wires the card may not keep up with 20 MHz: Nucleo then drops to 10, 5 and 1 MHz by itself (on the test bench it settles at 5 MHz, plenty for music). `-D NUCLEO_SD_PROBE=1` logs the idle MISO line and the card's answer to a reset.

```bash
tools/esp32.sh pins            # how to wire the module
tools/esp32.sh flash           # build and flash the firmware (first /dev/cu.usbserial-*)
tools/esp32.sh log             # restart the board and show its console
tools/esp32.sh bench           # scripted benchmark on the board: per-scene table in run/esp32-bench.txt
tools/esp32.sh sdktest         # SDK check on the board: opens Text, Photos, Video, Spotify and Terminal by itself
tools/esp32.sh emu             # the same firmware in the emulator (esp32-ili9341 machine, below)
```

| Module | ESP32 | | Module | ESP32 |
|---|---|---|---|---|
| SCK | GPIO18 | | T_CLK, SD_SCK | GPIO14 |
| SDI (MOSI) | GPIO23 | | T_DIN, SD_MOSI | GPIO13 |
| SDO (MISO) | GPIO19 | | T_DO, SD_MISO | GPIO16 |
| CS | GPIO27 | | T_CS | GPIO25 |
| DC | GPIO26 | | SD_CS | GPIO4 |
| RESET | GPIO33 | | audio (PDM, optional) | GPIO22 |
| LED | GPIO21 (PWM) | | T_IRQ | GPIO32 (wakes from standby) |
| VCC | VIN (5 V, J1 open) | | GND | GND |

SCK and SDI must stay on GPIO18 and GPIO23, the native VSPI pins: only there does the SPI bus reach 80 MHz. SDO lets Nucleo read the panel's scan line, so frames go out ahead of or behind the beam, never across it. Without it, Nucleo paces frames from a timer. The touch shares its bus with the microSD, not with the display, which keeps VSPI to itself. With J1 open the module has its own 3.3 V regulator, so VCC goes to the board's 5 V. Pins, SPI clock (80 or 40 MHz) and touch orientation are in `menuconfig` › Nucleo; on this module LED goes through 1 kΩ to the base of a transistor, so a GPIO can dim it. The card's DO has no pull-up on the module, so SD_MISO needs a pin with an internal pull-up (not 34–39). The microSD pins are on the 4-pin J4 header, which some modules ship without pins soldered.

**Measured on a real ESP32-D0WD-V3** at 240 MHz, SPI at 80 MHz, without a panel attached (timing from the timer):
- **0 lost frames in every benchmark scene except Water.** Water loses 15 frames over 4.5 s of waves, about 56 fps, because its frames are full-screen and the photo is read from flash.
- **Steady animations take 7–14 ms per frame:** 3D, the lock screen's point cloud, the piano, scrolling.
- **Full-screen transitions are at the limit of the bus.** A full 240 × 320 frame is 153.6 KB, 15.4 ms at 80 MHz, close to the 16.9 ms of a 59.3 Hz refresh. Building the next scene while the last strips are on the bus keeps the cadence.
- **About 50 KB of internal RAM stays free while running**, with the microSD mounted too. Water simulates on 4 × 4 pixel cells instead of 2 × 2 to fit.

**With a real module** (a LAFVIN 3.2", the lcdwiki MSP3218 board) on jumper wires, Nucleo runs at 60 fps with no lost frames in steady scenes. 80 MHz holds, the scan line reads 47 times out of 47, and the touch needed no calibration. The display can be mounted upside down: `sdkconfig.esp32.board` sets that for the board build only, and the emulator keeps the module the right way up.

The module found three things the emulator couldn't:
- **One read was enough to turn the screen white.** Nucleo keeps the panel's CS low, so the controller counts bits without a break. Reads with a dummy clock (04h, 09h, 45h) take one clock more than the 24 Nucleo gives. The next command then arrives one bit off, and from there every command and pixel is garbage. CS now goes up and down after each read, which resets the count.
- **The frame rate divider must stay at 1.** With the oscillator halved (B1h 01 ..), the controller reports display on, sleep out and booster OK, but the glass stays white. Nucleo now runs the full oscillator.
- **The panel's oscillator is 16% fast.** It refreshed at 71 Hz instead of 61, where a full screen (15.4 ms of bus at 80 MHz) no longer fits in a refresh. At boot Nucleo measures the real rate and lengthens the vertical blanking (B5h) to bring it to 60 Hz. The longer blanking also leaves more time to write without tearing.

The backlight dims through GPIO21, which drives a transistor on the module. The brightness slider stops at 20%, about 4% of the light, so the screen can't be turned off by mistake. The PWM runs at 300 kHz: at 20 kHz the steps in the LED current disturbed the module's supply, and the 80 MHz writes lost bits below 100% brightness (31 strips out of 80 corrupted at 50%, measured by reading the panel memory back; none at 300 kHz). The emulated panel now answers register reads (0Ah, 0Bh, 0Ch, 0Dh, 0Fh, D3h) as this module does. It doesn't model the bit slip or the halved oscillator yet.

### The ESP32 + ILI9341 emulator

`tools/esp32.sh emu` runs the ESP32 firmware itself, the same binary that goes on the board, in a new QEMU machine, `esp32-ili9341` (`hw/xtensa/esp32_ili9341.c.inc`). It is Espressif's ESP32 with what the module adds:
- **the general-purpose SPI controllers** SPI2 and SPI3 with their DMA (`hw/ssi/esp32_gpspi.c`), the way the ESP-IDF `spi_master` driver programs them. Every transaction lasts what the clock register says, so an 80 MHz frame takes 15.4 ms as on the board;
- **the ILI9341** on SPI3: 59 Hz refresh, scan line readable with command 45h, ID 00 93 41, BGR and MADCTL as on the module;
- **the XPT2046 touch** on SPI2: the mouse is your finger;
- **the microSD in SPI mode** on the same bus (`--sd IMG`). QEMU's card model needed three fixes to answer ESP-IDF's `sdspi` driver as a real card does (`hw/sd/sd.c`, `hw/sd/ssi-sd.c`). It also has the real module's timing: an access time before each block read, busy time after each block written, and data CRC errors above 5 MHz like the jumper-wired module, so the firmware falls back to 5 MHz here too. Measured at `--cpu-mhz 240 --bench`: 402 KB/s raw reads, 243 KB/s file reads and 275 KB/s file writes, against 405, 249 and 273 KB/s on the board;
- **the I2S0** with its own DMA, in PDM mode on GPIO25 (`hw/audio/esp32_i2s.c`): Music and Piano play on the Mac's speakers, at the rate the clock dividers give (44,102.8 Hz for 44.1 kHz, as on the chip);
- **the BOOT button** on GPIO0: B or Space;
- **the eFuses** of an ESP32-D0WD-V3 (chip revision 3.0) and a MAC address of its own.

```bash
tools/esp32.sh emu --sd run/media.img           # window, 240 × 320 at 2×
tools/esp32.sh emu --real-size                  # window as big as a 2.8" module
tools/esp32.sh emu --bench --headless --fresh   # scripted benchmark at 240 MHz in exact virtual time
tools/esp32.sh emu-s3                           # the light build compiled for the S3, on a 240 × 320 glass
```

**Measured in the emulator** (`--bench --sd run/media.img`, 240 MHz, exact virtual time, 34 scenes including Music and Water while a song plays):
- **No lost frames out of 4,937 refreshes, none torn.**
- **Water loses no frames here, but 15 on the real board:** its frames take 16–18 ms and the cadence holds only by building the next scene during the last strips. The emulator doesn't charge for reading the photo from flash. Glyph, whose dot field now spans the whole 240 px width, is in the same position: 16.4 ms frames, so it may lose some on the board too.
- **Rotating 3D points takes 6.8 ms per frame, 7.4 ms on the real chip.** The emulator is a little optimistic, as on the S3.

The emulator also found a bug that the board without a microSD couldn't show. With the card mounted, FAT kept 4 KB buffers for each file that can be open, leaving 13 KB of RAM: Water didn't start and the MP3s didn't open. The buffers are now the size of the card's 512-byte sectors, and 49 KB stay free.

**Water while Music plays.** During a song the MP3 player holds 39 KB, 28 of them for the state of Espressif's decoder, which can't be shrunk. That leaves 15 KB free, not enough for Water's three 10 KB surfaces. Water then simulates on 8 × 8 cells (5 × 5 when there's room) but still draws in 4 × 4 blocks, with the slope interpolated between cell centres, so it looks like the normal mode. In the emulator that scene draws in 12.2 ms, loses no frames and the audio has no gaps. On the board, where Water is already at the limit, it remains to be measured.

**Files and Music share the same few KB.** Files reserved 14 KB for any folder's list and kept them after closing. While a song played it couldn't find a block that size and stayed on READING. Opened before the song, it left the MP3 decoder without its 28 contiguous KB, and Music skipped every song in silence. Now the list grows with the folder (under 2 KB for a few files) and is freed when the app closes. If the decoder still finds no memory, Music stops on that song and says so.

**SPI interrupts and cores.** In the emulator the firmware sometimes crashed at boot, right after mounting the card (LoadProhibited in `spi_bus_lock_bg_exit`). ESP-IDF's bus lock passes the bus between the interrupt and a task making synchronous transactions. If the task runs on the other core, it can release the bus while the interrupt is still on its way out, and the interrupt then reads a device that is no longer there. The display does this exchange at every strip, the microSD at every read. Both buses now have their interrupt on core 1, with the UI and the decoder, and everything that uses them runs there, display start-up included. Emulation widens the window, but the race is the chip's own: 10 boots out of 10 are now clean, where about one in three crashed before. A crash also left the emulator's I2S interrupt raised and the firmware rebooted in a loop: that was the model's fault, and it is fixed.

**A Mac that pauses the emulator.** Left open for two hours with the screen off, the window ended up rebooting in a loop. macOS had stopped QEMU for a moment: the interrupt watchdog's deadline passed before the CPUs could feed it, and the firmware panicked. The reboot then exposed two gaps in Espressif's models. The timer group kept a watchdog interrupt from before the panic, and the DPORT register that ESP-IDF uses to reset peripherals at boot (`PERIP_RST_EN`) did nothing. On the chip that reset clears the interrupt; in the emulator the task watchdog's handler ran before it existed, at every boot. Both are fixed. In real time the watchdogs also restart now when their deadline is more than 50 ms in the past, because that means the Mac stopped, not the firmware. A firmware that really hangs still trips them, and the exact-time benchmark doesn't change.

## Website

`docs/index.html` is Nucleo's product page. To publish it with GitHub Pages, choose Settings › Pages › branch `main`, folder `/docs`. It uses the system's own look: Space Grotesk, the 5 × 7 dot matrix, the colour tokens and the springs. Its animations are ports of the firmware's code:
- the lock screen you can unlock (passcode 1234) and its point cloud (`lock.c`);
- the three 3D pages, in WebGL (`app3d.c`);
- the water's integer wave equation (`water.c`);
- apps that open from their tiles with the system's springs (`motion.c`).

The benchmark chart uses the real per-scene results. The text is in English and Italian.

## Video and screenshots

```bash
tools/demo-video.sh            # builds the demo firmware, records the scripted tour, writes docs/media/
tools/web-screens.sh           # screenshots of the Sync web app (headless Chrome on the device simulator)
```

The demo build (`-D NUCLEO_DEMO=1`) follows a fixed script in `os/main/autopilot.c`, starting from the lock screen. The emulator records it with `ESP32S3_PANEL_DUMP=FILE`: every panel refresh is appended to FILE as raw RGB24 172×320, so in exact virtual time the file is a true 60 fps video. Pixels are recorded at full brightness, as in a screenshot (add `ESP32S3_PANEL_DUMP_BACKLIGHT=1` to apply the backlight level too). The board's audio comes from `--wav`.

## Status and known limits

- **Wi-Fi on the real ESP32-S3 board:** the code (own access point, or the home network saved from the web app) compiles, but it has not been run on that hardware yet. On the ESP32 + ILI9341 board Wi-Fi, Spotify and the SSH terminal run next to everything else; with local music playing there isn't room for Spotify's TLS (it waits and says so).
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
