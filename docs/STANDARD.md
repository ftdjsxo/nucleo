# The Nucleo Standard

*Version 0.1. [Italiano](STANDARD.it.md)*

Nucleo is an operating system and user interface for ESP32-S3 boards with a small display. This document sets out what Nucleo means by *fluid*, how that is measured, and which UI/UX components and motion rules every Nucleo screen uses. An app or a port to another board is Nucleo-conformant when it meets every requirement marked **must**.

The numbers below come from the code in `os/main` and from the reference benchmark. When this document and the code disagree, the code is the bug.

## 1. Reference hardware

| | |
|---|---|
| Board | Waveshare ESP32-S3-Touch-LCD-1.47 |
| SoC | ESP32-S3, 2 × Xtensa LX7 at 240 MHz, PIE vector extension |
| Memory | 512 KB internal SRAM, 8 MB octal PSRAM, 16 MB flash |
| Display | JD9853, 172 × 320, RGB565, 4-wire SPI at 80 MHz, 60 Hz panel refresh (338 lines per frame) |
| Touch | AXS5106L, I²C, sampled once per frame |
| Audio | Passive buzzer on GPIO2, driven by I2S0 in PDM mode at 52 083 Hz |
| Storage | microSD over SDMMC, 4-bit at 40 MHz, FAT32 with long names |
| Radio | Wi-Fi 2.4 GHz and Bluetooth LE 5.0 (no Bluetooth Classic, no LE Audio) |

Ports to other ESP32-S3 boards keep the same rules. Only the numbers tied to the panel (resolution, bus speed, refresh) change.

**Light profile: ESP32 + ILI9341.** The classic ESP32 without PSRAM, with a 240 × 320 ILI9341 SPI module, runs the same shell without Video, Photos, Spotify and Sync.
- **Bus:** a full frame takes 15.4 ms of SPI at 80 MHz, 92% of a 59.3 Hz refresh. So full-screen updates may take longer than one frame from start to finish, as long as no refresh is lost: the next scene is built while the last strips are on the bus.
- **Measured on the chip:** 0 lost frames in every benchmark scene except Water (see the README).

## 2. Fluidity requirements

**F1. Frame cadence.** The UI **must** run at 60 frames per second, locked to the panel's refresh, with a budget of 16.67 ms per frame. A frame is presented only when it fits the scan: the changed rows are sent ahead of or behind the beam, never across it (on the reference board the beam position comes from the panel's `45h` command; a TE pin works the same way).

**F2. No lost frames.** In the reference benchmark (§3), every scene **must** have 0 frames over budget and 0 lost frames at 240 MHz. In the pessimistic profile (125 MHz) the playing parts of every scene (scrolling, video, animation) **must** have 0 lost frames. Only the first frames of a transition that redraws the whole screen (opening or closing an app, the lock screen appearing) may lose at most a few frames.

**F3. No tearing.** No refresh may show two different frames. The emulated panel counts torn refreshes. The benchmark **must** report 0 at 240 MHz.

**F4. Input.** The finger is sampled once per frame and resampled to the frame's time. A press **must** show feedback on the next frame (press scale, §5.4). Releases carry the finger's velocity into springs and scrolls. The UI task **must never** wait for storage, network or a decoder.

**F5. Audio.** Audio output **must** be continuous: no underruns, no repeated buffers. The mixer has the highest priority in the system. Pause and resume use a 5 ms ramp, so there are no clicks.

**F6. Video.** Video **must** play at its frame rate (30 fps) without skipped frames. The video clock follows the audio actually leaving the speaker: it snaps when the error exceeds 120 ms and otherwise corrects 6% per frame.

**F7. Background work.** Decoding, file access, networking and image loading **must** run on their own tasks or queues. Results reach the UI as complete, published objects: a double buffer or a message, never a half-written structure.

**F8. Measured, not assumed.** A change that touches the frame path **must** be measured with the benchmark at both CPU profiles before it is merged. A port **must** be measured on its real board (§3.3).

## 3. How fluidity is measured

### 3.1 The benchmark

`tools/bench.sh` builds Nucleo with `NUCLEO_AUTOPILOT=1`. A script inside the firmware (`os/main/autopilot.c`) performs the same gestures every time, timed by the firmware's own clock, through more than fifty scenes: every app, scrolling, transitions, the control center, music, video, photos and the lock screen. For each scene it prints:

| Column | Meaning |
|---|---|
| frame | refreshes in the scene |
| ridis. | frames actually redrawn (dirty rectangles) |
| medio / max | average and worst frame time, from start of work to end of transfer |
| render | time spent rasterizing |
| >16.7 | frames over the 16.67 ms budget |
| persi | refreshes that showed nothing new when a frame was due |

The last line reports the panel's refreshes and how many were torn.

### 3.2 The emulator and its limits

The benchmark normally runs in QEMU with the reference board's peripherals modelled (`esp32s3-lcd147`), in exact virtual time: one instruction per nanosecond step (`--cpu-mhz 240 --bench`). The SPI bus, the panel scan, I2S, DMA and timers keep their real timing.

What the emulator does **not** model, and where it is optimistic:

- **CPU cycles.** Every instruction costs one cycle. On the chip, loads, branches, multiplications and divisions cost more. Also, "240 MHz" in QEMU is a power-of-two step, so it is really 250 MHz.
- **Memory.** Cache misses, PSRAM and flash cost nothing in QEMU. On the chip, CPU copies between PSRAM and internal RAM run at roughly 40–55 MB/s, and PSRAM-to-PSRAM at roughly 25 MB/s. Moving one full 172 × 320 frame (110 KB) out of PSRAM therefore costs about 2–3 ms on the board and almost nothing in QEMU.
- **microSD latency.** Each command costs about 0.1–0.2 ms on the chip; in QEMU it is free.

Espressif's published JPEG figures for the ESP32-S3 put real decoding about 20–40% slower than the emulator. The **pessimistic profile** (`--mhz 125`, half the CPU speed) is the safety margin for these effects. It is not proof.

### 3.3 Verification on the real board

The board is the reference. `tools/bench-board.sh PORT` builds the same benchmark for the real board, flashes it over USB and collects the same table. The benchmark build also measures, on the chip, memory copy speed between internal RAM, PSRAM and flash, and prints it as `memoria:`.

A release is conformant when the board's table meets F2 and F3. Where the board and the emulator disagree, the board wins, and the emulator's model or the pessimistic margin is corrected.

## 4. Architecture rules

These rules are how Nucleo meets §2. Apps **must** follow them.

### 4.1 Priorities (`runloop.h`)

| Queue / task | Core | Priority | Used for |
|---|---|---|---|
| audio | 0 | 21 | mixer: a gap in the sound is heard more than a lost frame |
| main (UI) | 1 | 20 | input, animation, scene, drawing; nothing else |
| input | 0 | 19 | touch |
| render | 0 | 18 | second rasterizer of the frame's strips |
| interactive | 0 | 16 | work needed by the next frame (simulations) |
| vdec | 0 | 12 | video decoding |
| media | 1 | 10 | music decoding, library scan |
| utility | 0 | 8 | expected but not frame-bound work (sensors, folders, photos, network, Spotify) |
| background | 0 | 2 | logs, statistics |

The UI task never blocks. `rl_async()` sends work to a background queue, and `rl_main_async()` brings the result back at the start of a frame.

### 4.2 Rendering

- **Display list and dirty rectangles.** Each frame builds a list of drawing commands. Only regions whose commands changed are redrawn.
- **Strips.** Strips of 32 rows rotate through four DMA buffers in internal RAM. Both cores rasterize while the previous strip is on the bus.
- **Vector kernels.** Fills, blends and shading run on the PIE vector unit (`pie.S`, 8–16 pixels per instruction). Each kernel is checked against the scalar code at boot.
- **Images are copied, not blended.** A photo, video frame, cover or thumbnail is drawn with an opaque row copy (`gfx_custom`). Transitions involving images fade *through black* or slide over a darkened layer. Blending an image pixel by pixel takes the slow scalar path.
- **Avoid narrow translucent columns.** A translucent rectangle a few pixels wide falls back to scalar code for every row. Translucent overlays on images are applied during the copy with per-column alpha (`gfx_shade_span`).
- **Text is ASCII.** Fonts cover 32–126. Names and titles are folded to ASCII (`media_fold`).

### 4.3 Memory

Large buffers (frames, photos, covers, sample tables, JSON) live in PSRAM. DMA buffers and hot structures live in internal RAM. A full-screen PSRAM read costs about 2–3 ms on the chip (§3.2), so it **must** be counted in the frame budget.

Internal RAM is the scarce resource: with the network on, a few tens of KB are left. Task stacks and HTTP client buffers come from it. An app's worker tasks and connections **must** end when the app closes (`close`), so that the next user (the Sync server needs an 8 KB stack) finds the memory. Caches in PSRAM may stay.

### 4.4 Storage, network, media

- **Files** are written to a temporary name and renamed when complete.
- **The library** is double-buffered and rescanned once after a burst of changes.
- **HTTPS connections** stay open between requests, one per host.
- **Servers asking to slow down** (HTTP 429, `Retry-After`) are obeyed.
- **Video files** use FatFs fast seek, and reads are sector-aligned for direct DMA.

## 5. UI/UX components

### 5.1 Canvas and grid

| | |
|---|---|
| Canvas | 172 × 320 portrait. Media apps (video, rotated photos) use 320 × 172 landscape, with the board turned left |
| Margins | 8 px from the screen edges |
| Gaps | 8 px between tiles, 6 px between list rows (4 px in dense lists), 2 px in thumbnail grids |
| Status bar | 24 px, hidden in fullscreen apps |
| Touch targets | at least 34 × 34 px, 44 px or more for primary actions |

### 5.2 Color tokens

| Token | Value | Use |
|---|---|---|
| `C_BG` | `#000000` | background |
| `C_TILE` | `#161616` | tiles, rows, keys |
| `C_TILE2` | `#262626` | pressed state, pills, secondary surfaces, tracks |
| `C_TEXT` | `#F4F4F4` | primary text and icons |
| `C_TEXT2` | `#8E8E8E` | secondary text, labels |
| `C_TEXT3` | `#3C3C3C` | tertiary text, unlit dots |
| Accent | `#FF5A1F` orange (default), `#E8192C` red, `#F4F4F4` white | the active state; one accent, chosen in Settings |

An app that represents a brand may use its color in place of the accent. Spotify uses `#1ED760`.

### 5.3 Typography

- **Text:** Space Grotesk (OFL), rendered to bitmaps at build time in four sizes:

| Font | Ascent / descent / line | Use |
|---|---|---|
| `font_label` | 10 / 3 / 13 px | uppercase labels, subtitles, metadata (tracking 0.4–2.0) |
| `font_body` | 13 / 4 / 17 px | list titles, buttons |
| `font_title` | 17 / 5 / 22 px | large values |
| `font_head` | 24 / 8 / 32 px | page titles |

- **Dot matrix:** a 5 × 7 grid of round dots (`gfx_dottext`, `gfx_doticon`). It is used for the clock, page headings, counters and app icons.
  - Clock: pitch 6.2 px, dot 4.6 px, unlit dots at 10% opacity.
  - Headings: pitch 2.4 px, dot 1.9 px.
  - App icons: 7 × 7 dots.

### 5.4 Motion

Every animation is a spring with *response* (the period without damping, in seconds) and *damping* (the fraction of critical damping), interruptible at any moment while keeping its velocity, as in SwiftUI. The standard presets:

| Motion | Response / damping |
|---|---|
| Press (finger down) | 0.20 / 1.00 |
| Release | 0.38 / 0.58 |
| App opening (zoom from the tile) | 0.36 / 0.88 |
| App closing | 0.34 / 0.90 |
| Page or sheet push, control center | 0.34 / 0.90–0.92 |
| Switch | 0.30 / 0.78 |
| Toggle | 0.26 / 0.85 |
| Tile bounce | 0.35 / 0.60 |
| Backlight | 0.60 / 1.00 |

- **Press scale:** tiles 0.95, list rows 0.96, pills 0.92, round buttons 0.86, keypad keys 0.88.
- **Scrolling:** follows UIScrollView. Deceleration is 0.998 per millisecond, rubber banding uses c = 0.55, and the bounce-back spring is 0.55 / 1.00.
- **Reduce motion:** the "Less motion" setting replaces zooms with direct cuts.

### 5.5 Components

| Component | Specification |
|---|---|
| Tile | `C_TILE`, radius 18, label in `font_body`, 7 × 7 dot icon |
| List row | height 44–56 px, radius 12–14, title `font_body`, subtitle `font_label` `C_TEXT2`; active row in the accent with three moving bars |
| Back pill | `ui_draw_back()`: `C_TILE2` pill 28 px high, five-dot chevron, uppercase label naming the destination ("LIBRARY", "SETTINGS"), top-left at (8, 10–12) |
| Pill button | height 26–40 px, fully rounded; primary actions in the accent with black text |
| Round button | primary 52–56 px circle in the accent with a black icon; secondary icons in `C_TEXT` |
| Switch | 40 × 24 px track that turns to the accent, 19 px knob on a spring |
| Slider | 4–6 px track in `C_TILE2`, fill in `C_TEXT` or the accent, 14–16 px knob growing while dragged |
| Progress bar | 4 px track that thickens to 6 px while scrubbing, knob 8 → 16 px |
| Chevron | five dots, entering a page (right) or going back (left) |
| Activity bars | three 3.5 px bars moving with the audio: "this is playing" |
| Empty state | dot-matrix word (pitch 3.0), one line of `font_label` under it |
| Sheet | full screen, slides up or in from the right over the page, with a back pill |
| Keypad | 3 × 4 grid of 34 px circles with dot-matrix digits, "CANCEL" and a dot backspace |
| Marquee | titles wider than their box scroll after 2.5 s at 28 px/s, with a 36 px gap |
| Truncation | text in rows, pills and other fixed boxes that does not fit ends in "..." (`ui_row_text()`, `ui_fit()`), never cut mid-letter by the clip; it stops before the row's bars or chevron, and a subtitle drops its secondary part (the owner) before the main one (the count). Only player titles scroll (marquee) |
| Thumbnail grid | 3 columns of 56 px squares, 2 px gaps, centre-cropped |
| Media overlay | landscape; top and bottom shading applied during the frame copy; hides after 3 s |

### 5.6 Gestures and navigation

| Gesture | Effect |
|---|---|
| Swipe up from the bottom 28 px | close the app (home) |
| Swipe right from the left 14 px | close the app (back) |
| Pull down from the top 26 px | control center (12 px in fullscreen apps, so their top buttons stay usable; disabled in landscape apps) |
| BOOT button | lock |
| Swipe up on the lock screen | unlock, or show the keypad |

Inside apps, horizontal swipes page and vertical swipes scroll. The decision is made on the first 8 px of movement.

### 5.7 The app contract (`apps.h`)

An app is an `app_t`. It provides `prepare` (heavy one-time work, off the UI thread), `open`, `close`, `frame(now, dt)`, `draw(ox, oy)` and `touch(phase, x, y, vx, vy)`, plus the `fullscreen` and `landscape` flags.

- `draw` builds commands only. It **must not** do I/O or allocate per frame.
- `frame` advances springs and reads state published by background tasks.
- Shell services:
  - `ui_accent()`, `ui_draw_back()`, `ui_switch_app()`;
  - `ui_clock_hm()`, `ui_date_text()`;
  - the run loop and the media, network and Spotify modules.

## 6. Conformance checklist for a new app

- [ ] Nothing blocking in `frame`, `draw` or `touch`; I/O runs on queues or tasks.
- [ ] Images are drawn with opaque copies; transitions fade through black or slide.
- [ ] Colors, fonts, springs and press scales come from §5.
- [ ] A back pill on every page that is not the app's first.
- [ ] Empty, loading and error states drawn as in §5.5.
- [ ] Worker tasks and connections end on `close`; long text ends in "..." (§4.3, §5.5).
- [ ] Benchmark scenes added to `autopilot.c`; 0 lost frames at 240 MHz, and F2 met at 125 MHz.
- [ ] Measured on the real board with `tools/bench-board.sh` before release.
