/*
 * AgentFW - Phase 2: talk to OpenAI Realtime API
 * Board init identical to Phase 1; loopback replaced by Wi-Fi + WebSocket.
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

#include "wifi.h"
#include "openai_realtime.h"
#include "noor_control.h"

#define TAG "AGENTFW"

void gui_user_init(void)
{
    ui_init();
}

/* AW9523 IO expander: speaker amp, LCD reset, backlight (unchanged) */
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

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 1. IO expander: speaker amp on, backlight on */
    board_aw9523_device_init();

    /* 2. Audio codec board: ES8311 + ES7210 */
    ESP_LOGI(TAG, "[1] Codec board init");
    esp_periph_config_t periph_cfg = DEFAULT_ESP_PERIPH_SET_CONFIG();
    esp_periph_set_handle_t set = esp_periph_set_init(&periph_cfg);
    (void)set;

    audio_board_handle_t board_handle = audio_board_init();
    audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_BOTH, AUDIO_HAL_CTRL_START);
    audio_hal_set_volume(board_handle->audio_hal, 75);

    /* 3. Display + touch + LVGL */
    ESP_LOGI(TAG, "[2] Display init");
    gpio_install_isr_service(ESP_INTR_FLAG_SHARED);
    qmsd_board_config_t config = QMSD_BOARD_DEFAULT_CONFIG;
    config.board_dir = BOARD_ROTATION_0;
    config.touch.en = 1;
    config.backlight.value = 0;
    qmsd_board_init(&config);

    gui_user_init();

    /* 4. Network + AI */
    ESP_LOGI(TAG, "[3] Wi-Fi");
    wifi_connect_blocking();

    ESP_LOGI(TAG, "[4] OpenAI Realtime");
    openai_realtime_start();

    /* 5. Control plane (personas / hub status). Non-blocking: just spawns a
     * task, so a slow/down hub never delays boot. See noor_control.c. */
    ESP_LOGI(TAG, "[5] Control plane");
    noor_control_start();
}