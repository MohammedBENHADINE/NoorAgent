/*
 * AgentFW - Phase 1: board bring-up + audio loopback self-test
 *
 * Data path: mic -> I2S -> AEC -> G711A encode -> [loopback] -> G711A decode -> I2S -> speaker
 * This is the same path a network transport will use in Phase 2:
 * replace the loopback memcpy with WebSocket send/receive.
 *
 * Board init sequence is preserved verbatim from the vendor example
 * (AW9523 IO expander drives speaker-amp enable, LCD reset and backlight).
 */

#include <stdio.h>
#include "string.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "qmsd_board.h"
#include "qmsd_utils.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "board.h"

#include "i2c_device.h"
#include "aw9523.h"
#include "mkpb2016.h"

#include "AudioPipeline.h"

#define TAG "AGENTFW"

/* -------- UI (kept from vendor project) -------- */
void gui_user_init(void)
{
    ui_init();
}

/* -------- AW9523 IO expander: speaker amp, LCD reset, backlight --------
 * Copied unchanged from the vendor example: this powers the PA (speaker
 * amplifier) via PA_CTRL_PIN and lights the backlight LEDs. Do not skip. */
void board_aw9523_device_init(void)
{
    aw9523_init(AW9523_I2C_SDA_PIN, AW9523_I2C_SCL_PIN);
    aw9523_set_addr(0xB2 >> 1); // 0x59

    aw9523_io_set_gpio_or_led(BOARD_RESET_PIN >> 4, BOARD_RESET_PIN & 0x0f, AW9523_MODE_GPIO);
    aw9523_io_set_inout(BOARD_RESET_PIN >> 4, BOARD_RESET_PIN & 0x0f, AW9523_MODE_OUTPUT);
    aw9523_io_set_level(BOARD_RESET_PIN >> 4, BOARD_RESET_PIN & 0x0f, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    aw9523_io_set_level(BOARD_RESET_PIN >> 4, BOARD_RESET_PIN & 0x0f, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    aw9523_set_led_max_current(AW9523_37mA);
    aw9523_io_set_gpio_or_led(LCD_BL_0_PIN >> 4, LCD_BL_0_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_io_set_gpio_or_led(LCD_BL_1_PIN >> 4, LCD_BL_1_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_io_set_gpio_or_led(LCD_BL_2_PIN >> 4, LCD_BL_2_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_io_set_gpio_or_led(LCD_BL_3_PIN >> 4, LCD_BL_3_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_io_set_gpio_or_led(LCD_BL_4_PIN >> 4, LCD_BL_4_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_io_set_gpio_or_led(LCD_BL_5_PIN >> 4, LCD_BL_5_PIN & 0x0f, AW9523_MODE_LED);
    aw9523_led_set_duty(LCD_BL_0_PIN >> 4, LCD_BL_0_PIN & 0x0f, 128);
    aw9523_led_set_duty(LCD_BL_1_PIN >> 4, LCD_BL_1_PIN & 0x0f, 128);
    aw9523_led_set_duty(LCD_BL_2_PIN >> 4, LCD_BL_2_PIN & 0x0f, 128);
    aw9523_led_set_duty(LCD_BL_3_PIN >> 4, LCD_BL_3_PIN & 0x0f, 128);
    aw9523_led_set_duty(LCD_BL_4_PIN >> 4, LCD_BL_4_PIN & 0x0f, 128);
    aw9523_led_set_duty(LCD_BL_5_PIN >> 4, LCD_BL_5_PIN & 0x0f, 128);

    aw9523_io_set_gpio_or_led(PA_CTRL_PIN >> 4, PA_CTRL_PIN & 0x0f, AW9523_MODE_GPIO);
    aw9523_io_set_inout(PA_CTRL_PIN >> 4, PA_CTRL_PIN & 0x0f, AW9523_MODE_OUTPUT);
    aw9523_io_set_level(PA_CTRL_PIN >> 4, PA_CTRL_PIN & 0x0f, 1);
}

/* -------- Phase 1 self-test: mic -> speaker loopback -------- */
static void loopback_task(void *arg)
{
    ESP_LOGI(TAG, "Loopback: opening pipelines");

    recorder_pipeline_handle_t rec = recorder_pipeline_open();
    if (!rec) {
        ESP_LOGE(TAG, "recorder_pipeline_open failed");
        vTaskDelete(NULL);
    }

    player_pipeline_handle_t play = player_pipeline_open();
    if (!play) {
        ESP_LOGE(TAG, "player_pipeline_open failed");
        vTaskDelete(NULL);
    }

    const int frame_size = recorder_pipeline_get_default_read_size(rec); /* 160 B = 20 ms G711A @8 kHz */
    char *frame = heap_caps_malloc(frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame) {
        ESP_LOGE(TAG, "frame buffer alloc failed");
        vTaskDelete(NULL);
    }

    recorder_pipeline_run(rec);
    player_pipeline_run(play);

    ESP_LOGI(TAG, "Loopback running: speak into the mic, you should hear yourself (frame=%d bytes)", frame_size);

    int frames = 0;
    while (1) {
        int ret = recorder_pipeline_read(rec, frame, frame_size);
        if (ret == frame_size) {
            /* Phase 2: replace this call with websocket_send(frame),
             * and feed websocket_receive() into player_pipeline_write(). */
            player_pipeline_write(play, frame, frame_size);
            if ((++frames % 500) == 0) { /* every ~10 s */
                ESP_LOGI(TAG, "Loopback alive: %d frames (%.0f s of audio)", frames, frames * 0.02);
            }
        } else {
            ESP_LOGW(TAG, "recorder read returned %d (expected %d)", ret, frame_size);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void app_main(void)
{
    /* NVS: harmless now, required later for Wi-Fi/config storage */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 1. IO expander: speaker amp on, backlight on, peripheral resets */
    board_aw9523_device_init();

    /* 2. Audio codec board: ES8311 (speaker DAC) + ES7210 (mic ADC) */
    ESP_LOGI(TAG, "[1] Codec board init");
    esp_periph_config_t periph_cfg = DEFAULT_ESP_PERIPH_SET_CONFIG();
    esp_periph_set_handle_t set = esp_periph_set_init(&periph_cfg);
    (void)set;

    audio_board_handle_t board_handle = audio_board_init();
    audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_BOTH, AUDIO_HAL_CTRL_START);
    /* Moderate volume: at 90 the mic->speaker loop can howl (feedback).
     * AEC suppresses most of it, but start lower and raise carefully. */
    audio_hal_set_volume(board_handle->audio_hal, 60);

    /* 3. Display + touch + LVGL */
    ESP_LOGI(TAG, "[2] Display init");
    gpio_install_isr_service(ESP_INTR_FLAG_SHARED);
    qmsd_board_config_t config = QMSD_BOARD_DEFAULT_CONFIG;
    config.board_dir = BOARD_ROTATION_0;
    config.touch.en = 1;
    config.backlight.value = 0;
    qmsd_board_init(&config);

    gui_user_init();

    /* 4. Loopback self-test (replaces rtc_initial) */
    ESP_LOGI(TAG, "[3] Starting audio loopback self-test");
    xTaskCreatePinnedToCore(loopback_task, "loopback", 8192, NULL, 10, NULL, 1);
}