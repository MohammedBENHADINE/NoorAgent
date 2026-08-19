# Esp32AgentDevKit

[Chinese](./README_CN.md)

## Application Overview

`Esp32AgentDevKit` ("Noor") is a voice assistant firmware for an ESP32-S3 board with an LCD
touchscreen and a speaker/mic codec. Microphone audio is streamed to the **OpenAI Realtime API** over a
WebSocket and the model's spoken reply is streamed back to the speaker — full-duplex, with the codec's
AEC cancelling the speaker signal out of the mic so the assistant doesn't hear itself.

- **Transport / format**: raw WebSocket + hand-built JSON (cJSON) against the GA Realtime schema; audio
  is `audio/pcma` (G711 A-law, 8 kHz) in both directions.
- **Turn taking**: server-side VAD — the model decides when you've stopped talking; there is no
  push-to-talk.
- **Barge-in**: tapping the screen silences the current reply immediately and cleanly (see below).
- **Config**: Wi-Fi credentials and the OpenAI key/model/voice/system-prompt live in
  `main/app_config.h` (currently `#define`s; "Phase 3: move to NVS").

### Screen UI — the Noor robot face

The screen is an animated green **robotic face** (LVGL 8.3.1) that reflects the conversation state in
real time. It is built in `main/ui_code/noor_face.c` and driven by a small state enum set from the
Realtime events in `main/openai_realtime.c`:

| Face state       | Look                                             | Trigger (Realtime event)                     |
|------------------|--------------------------------------------------|----------------------------------------------|
| **Disconnected** | dim, flat eyes                                   | boot / websocket disconnect                  |
| **Idle** (sleepy)| half-lidded eyes, slow glow "breathing", `z z z` | `response.done` drained · session idle       |
| **Listening**    | wide bright eyes + pulsing rings                 | `input_audio_buffer.speech_started`          |
| **Thinking**     | eyes glance up, bouncing dots                    | `input_audio_buffer.speech_stopped`          |
| **Speaking**     | 5-bar equalizer "mouth" lip-syncs                | `response.output_audio.delta` (until drained)|

The eyes are rounded-rect `lv_obj`s (blink/lid via `transform_height`), the mouth is five bars, and the
rings/dots/`z z z` are `lv_anim` loops — a periodic `lv_timer` on the GUI task applies state changes,
random blinks and the speaking rhythm. `noor_face_set_state()` is a thread-safe int store, so the
websocket task drives the face without holding the LVGL lock.

Also on screen:

- **Tap anywhere = barge-in.** The whole screen is the touch target → `openai_realtime_interrupt()`,
  which cancels the reply, flushes the player, and **drops any already-queued audio** so playback stops
  at once instead of resuming a second later. The face stays *Speaking* until the audio has actually
  drained (not merely when `response.done` arrives), so it never goes sleepy mid-sentence.
- **Volume slider** along the bottom — its own touch zone (an `lv_slider`, so it never triggers a
  barge-in). It drives the ES8311 DAC via `audio_codec_set_volume()` in `main/AudioPipeline.c`
  (`audio_hal_set_volume()`), 0–100 %, with a speaker icon and live percentage.
- A green **NOOR** wordmark at the bottom.

### Source map (`main/`)

| File                          | Responsibility                                                      |
|-------------------------------|--------------------------------------------------------------------|
| `main.c`                      | boot: NVS, IO-expander/codec init, display + UI, Wi-Fi, start RT    |
| `openai_realtime.c`           | Realtime WebSocket client, mic uplink, playback pacing, barge-in    |
| `AudioPipeline.c`             | ESP-ADF recorder/player graphs (G711A, AEC/AGC) + speaker volume    |
| `wifi.c`                      | blocking STA connect                                                |
| `ui_code/noor_face.{c,h}`     | the animated face, volume slider, wordmark, tap-to-interrupt        |
| `ui_code/ui.c`, `screens/`    | LVGL screen bootstrap (the face is loaded as the main screen)       |

## Build, Flash, Monitor

With ESP-IDF v5.3.2 and ESP-ADF v2.7 set up (see below), from the project root:

```sh
idf.py build
idf.py -p <PORT> flash monitor      # e.g. -p /dev/ttyACM0
idf.py menuconfig                    # board/audio selection
```

Target is fixed to `esp32s3` (octal SPIRAM, custom audio + QMSD boards) via `sdkconfig.defaults`.

## 1. Software Environment Preparation

### 11.1 IDF Version

- **Version**: 5.3

- **Download Link**: [IDF v5.3.2](https://github.com/espressif/esp-idf/tree/v5.3.2)

- **Clone Command**:

  ```
  git clone -b v5.3.2 --recursive https://github.com/espressif/esp-idf.git
  ```

### ADF Version

- **Version**: 2.7

- **Download Link**: [ESP-ADF v2.7](https://github.com/espressif/esp-adf/tree/v2.7)

- **Clone Command**:

  ```
  git clone -b v2.7 --recursive https://github.com/espressif/esp-adf.git
  ```

### 1.3 QMSD-ESP32-BSP

- **Download Link**: [QMSD-ESP32-BSP](https://github.com/smartpanle/QMSD-ESP32-BSP)

- **Clone Command**:

  ```
  git clone -b v5.3.2 --recursive https://github.com/smartpanle/QMSD-ESP32-BSP.git
  ```

## 2. Environment Configuration

### 2.1 IDF Environment Configuration

Refer to the `README.md` file in  `esp-idf` for configuration instructions.

### 2.2 ADF Environment Configuration

1. **Download ESP-ADF**:

   Use the clone command to download ESP-ADF locally.

2. **Apply Patches**:

 Navigate to the  `esp-adf/idf_patches ` directory and follow the instructions in the  `README.md ` file to apply the patches corresponding to the esp-idf version.

3. **Add `ADF_PATH` Environment Variable**:

   - **Method 1**: Follow the instructions in the `README.md` file of `esp-adf` to add the variable.

     ```linux
     export ADF_PATH="esp-adf path"
     eg: export ADF_PATH=~/esp/esp-adf
     ```

   - **Method 2**: Modify the path in the `CMakeLists.txt` file.

     ```cmake
     if(NOT DEFINED ENV{ADF_PATH})
         set(ENV{ADF_PATH} "esp-adf path")
     endif()
     ```

### 2.3 QMSD-ESP32-BSP Environment Configuration

The project already includes `QMSD-ESP32-BSP.` Refer to the `README.md` file in `QMSD-ESP32-BSP` for configuration instructions.

## 三、Common Issues

### 3.1 lcd_periph_signals Error

**Solution**: Modify the `QMSD-ESP32-BSP/components/qmsd_screen/rgb_panel/qmsd_lcd_panel_rgb.c` file，change the esp-idf version check.

```c
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 2)
#define lcd_periph_signals lcd_periph_rgb_signals
#endif
```

### 3.2 No Sound

**Solution**： Change the`esp-adf`version to 2.7. Refer to section 2.2 for the installation method.

## 4. Notes

- **`esp_peripherals`**: Sourced from `esp-adf/components/esp_peripherals`，mainly modified the `i2c_bus.c` and `i2c_bus.h` files to adapt to the I2C library used by the screen.
- **`board_to_adf`**: Initializes the drivers for `ES7210` and `ES8311`，For any questions, refer to `ESP-ADF`。
- **`QM-Y1091-4832`**: Screen driver configuration section.