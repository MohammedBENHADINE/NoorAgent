# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

`Esp32AgentDevKit` (repo dir name `NoorAgent`) is an ESP-IDF firmware project for an ESP32-S3 board with an
LCD touchscreen and speaker/mic codec. It runs a voice assistant: mic audio streams to the OpenAI Realtime
API over a WebSocket and the model's spoken reply streams back to the speaker. Development is tracked as
"phases" (see git log): Phase 1 was board bring-up + a mic→speaker loopback self-test; Phase 2 (current)
replaces the loopback with the OpenAI Realtime integration.

## Build environment

This is a three-SDK stack that must be assembled outside this repo before anything will build:

- **ESP-IDF v5.3.2** — clone with `git clone -b v5.3.2 --recursive https://github.com/espressif/esp-idf.git`,
  then source `export.sh` (`. $IDF_PATH/export.sh`) to get `idf.py` on PATH.
- **ESP-ADF v2.7** — clone with `git clone -b v2.7 --recursive https://github.com/espressif/esp-adf.git`.
  Provides the audio pipeline framework (`audio_pipeline`, `audio_element`, `i2s_stream`, `g711_encoder`,
  `algorithm_stream` AEC/AGC, etc.) that `main/AudioPipeline.c` builds on. Apply the IDF-version patches in
  `esp-adf/idf_patches` before building. Set `ADF_PATH` (env var, or edit the fallback path in the root
  `CMakeLists.txt`) — the default sdkconfig requires ADF v2.7 specifically; other versions are known to break
  audio (see readme "No Sound" note).
- **QMSD-ESP32-BSP** — vendored in-tree at `qmsd-esp32-bsp/` (not a git submodule; it's just committed), so
  no separate clone/env var is needed for normal work. It supplies the screen/touch/board bring-up layer
  (`qmsd_board_init`, LVGL glue, board pin definitions for the panel families under
  `qmsd-esp32-bsp/components/qmsd_board/board/esp32-s3/`).

Build/flash/monitor use the standard ESP-IDF CLI once the above is sourced:

```sh
idf.py build
idf.py -p <PORT> flash monitor
idf.py menuconfig     # board/audio selection lives under the custom-board Kconfig entries
```

There is no separate test suite in this repo (the `esp_peripherals` component under `components/` has a
vendored `test/` dir, but it belongs to the upstream ESP-ADF component, not this app).

Target is fixed to `esp32s3` with octal SPIRAM, custom audio board, and custom QMSD board
(`sdkconfig.defaults`). If `sdkconfig`/`sdkconfig.old` drift from `sdkconfig.defaults`, defaults win after
`idf.py fullclean`.

## Architecture

**`main/`** is the actual application; everything else (`components/`, `qmsd-esp32-bsp/`,
`managed_components/`) is vendored framework/BSP code, normally not something you'd edit unless working
around a driver bug (see readme §3 "Common Issues" for one known patch to
`qmsd-esp32-bsp/.../qmsd_lcd_panel_rgb.c`).

`main/CMakeLists.txt` globs **all** `.c`/`.cpp` under `main/` recursively into one component — there is no
per-file registration to maintain, but it also means every `.c` anywhere under `main/` (including
`ui_code/`) is compiled as part of the `main` component, not as the separate `ui` library its own
(unused) `ui_code/CMakeLists.txt` describes.

Runtime call chain (`main/main.c: app_main`):
1. NVS init.
2. `board_aw9523_device_init()` — bit-bangs the AW2013/AW9523 IO expander to power the speaker PA, drive LCD
   reset, and set backlight PWM. Copied verbatim from the vendor example; order matters (reset pulse before
   backlight/PA).
3. Audio codec board init via ESP-ADF (`audio_board_init()`, ES8311 DAC + ES7210 ADC through
   `components/board_to_adf`).
4. Display: `qmsd_board_init()` (QMSD BSP) + `gui_user_init()` → `ui_init()` (LVGL UI in `main/ui_code/`,
   originally SquareLine Studio-generated, hand-trimmed to one screen — see comment at top of
   `main/ui_code/ui.h`).
5. `wifi_connect_blocking()` (`main/wifi.c`) — blocks until an IP is obtained; static STA credentials.
6. `openai_realtime_start()` (`main/openai_realtime.c`) — opens the WebSocket and starts the mic uplink task.

**`main/main_phase1.c`** also defines `app_main` (the Phase 1 loopback self-test) but is dead code in
practice: the linker only pulls `main.c.obj` out of `libmain.a` because something in the link already
resolves `app_main` from there first, so `main_phase1.c`'s symbols are simply never referenced. It's kept
as a reference/rollback path for board-bring-up debugging, not as a build-time alternative — don't expect
a `#define`/Kconfig toggle to switch between them.

**Audio pipeline** (`main/AudioPipeline.c`, wraps ESP-ADF's `audio_pipeline`/`audio_element` graph):
- Recorder graph: `i2s (mic, 8 kHz mono)` → `algo` (AEC + AGC via `algorithm_stream`, cancels the speaker
  signal picked up by the mic) → `g711a` encoder → `raw` (drained by `recorder_pipeline_read`).
- Player graph: `raw` (fed by `player_pipeline_write`) → `g711a` decoder → `i2s (speaker, 8 kHz mono)`.
- The codec choice (G711A vs. Opus vs. AAC) is a compile-time `#define` block at the top of the file
  (`CONFIG_CHOICE_G711A_ENCODER` etc.) — currently G711A is active; the Opus/AAC paths are unused legacy
  branches, not independently maintained.
- Playback is paced through a queue + `esp_timer` polling every 20 ms rather than a dedicated task (the
  commented-out `player_thread` is the old pthread-based approach, superseded).
- `player_pipeline_flush()` exists specifically for barge-in: it drains the playback queue without leaking
  or double-freeing buffers, then re-arms the initial buffering delay.

**OpenAI Realtime client** (`main/openai_realtime.c`): raw WebSocket + hand-built JSON (via `cJSON`) against
the GA Realtime API schema — audio format `audio/pcma` (G711 A-law) both directions, server-side VAD, so
there's no local push-to-talk logic; the assistant decides when you've stopped talking. Mic audio is
batched 100 ms at a time (5×20ms G711A frames) before being base64-encoded and sent as
`input_audio_buffer.append`; incoming `response.output_audio.delta` events are base64-decoded and paced into
the player queue by `enqueue_playback()` so OpenAI's bursty delivery doesn't overflow the player's queue.
Barge-in (`openai_realtime_interrupt()`, wired to the on-screen button via `main/KeyHandle.c`) sends
`response.cancel` + flushes the player queue + sends `input_audio_buffer.clear`, in that order, so playback
stops immediately rather than draining whatever was already in flight.

**Configuration**: `main/app_config.h` holds Wi-Fi SSID/password and the OpenAI API key/model/voice/system
prompt as `#define`s — currently hardcoded (the comment marks this "Phase 3: move to NVS"). Treat any value
in that file as a live secret already in git history, not a placeholder — don't paste new real credentials
into it either; if you need to change credentials, ask how they want them handled instead of committing
another one.

**Board variants**: `qmsd-esp32-bsp/components/qmsd_board/board/esp32-s3/` contains pin/driver definitions
for several physical panels (ZX2D10..., ZX3D..., ZX4D..., ZX7D...); the active one is selected via
`CONFIG_QMSD_BOARD_CUSTOM` + Kconfig, not by editing source. `components/QM-Y1091-4832` is this project's
own custom screen board definition (per the top-level readme, "screen driver configuration section"), and
`components/board_to_adf` is this project's custom *audio* board (ES7210/ES8311 init), bridging QMSD's board
model into ESP-ADF's `audio_board_init()` expectations.
